/* The Direct3D 11 and DXGI calls of 64-bit programs, written on Metal. Shaders come only from the built library
   (W64_SHADERS folder or the app's Resources: shaders.metallib + shaders.json); the app cannot make them. */
#include "w64.h"
#include <TargetConditionals.h>
#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
typedef UIView W64NativeView;
typedef UIWindow W64NativeWindow;
#else
#import <Cocoa/Cocoa.h>
typedef NSView W64NativeView;
typedef NSWindow W64NativeWindow;
#endif
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "d3d11_vtbl.h"
void *w64_proc_or_missing(const char *dll, const char *name);
#define E_INVALIDARG 0x80070057u
#define E_NOINTERFACE 0x80004002u
#define E_FAIL 0x80004005u
typedef struct obj obj;
enum { K_DEV = 1, K_CTX, K_BUF, K_TEX, K_SRV, K_RTV, K_DSV, K_UAV, K_SH, K_IL, K_BLEND, K_DS, K_RS, K_SAMP, K_QUERY, K_FACTORY, K_ADAPTER, K_OUTPUT, K_SWAP, K_DXGIDEV };
typedef struct { uint32_t fmt, aspect; MTLPixelFormat pf; uint32_t bpp, blk; } fmtinfo;
struct obj { void **vt; int ref, kind; const char *iface, *also; obj *res; void *priv;
    id<MTLCommandBuffer> wcb; /* last GPU work that wrote this staging resource */ /* buffer */ id<MTLBuffer> buf; uint32_t size, usage, bind, cpu, misc, stride; void *shadow;
    /* texture */ id<MTLTexture> tex; uint32_t w, h, d, mips, arr, fmt, samples, dim; id<MTLBuffer> stg; uint32_t stgoff[512], stgpitch[16];
    /* view */ uint32_t vfmt, first, num, vmip, vslice, vcount, vdim, desc[8];
    /* shader */ const void *code; uint64_t ncode; id<MTLFunction> fn; NSDictionary *bi; id<MTLComputePipelineState> cps; char name[64]; int lazy; struct obj *var[8], *vgs[8];
    /* layout */ struct { char sem[32]; uint32_t idx, fmt, slot, off, cls, step; } el[32]; int nel;
    /* state */ uint32_t st[72]; id<MTLDepthStencilState> dss; id<MTLSamplerState> ss;
    /* query */ uint32_t qtype; id<MTLCommandBuffer> qcb; uint32_t qoff[16]; int nq; uint64_t qval;
    /* swap chain */ W64NativeWindow *win; CAMetalLayer *layer; obj *back; };
static id<MTLDevice> g_dev; static id<MTLCommandQueue> g_q; static id<MTLCommandBuffer> g_cb, g_last; static id<MTLRenderCommandEncoder> g_re; static id<MTLLibrary> g_lib; static NSDictionary *g_bind;
static obj *g_device, *g_ctx; static NSMutableDictionary *g_pso; static id<MTLBuffer> g_vis; static uint32_t g_visn; static id<MTLSamplerState> g_defsamp;
typedef struct { obj *sh, *cb[14], *srv[128], *samp[16]; uint32_t cbo[14]; } stage;
static struct { stage s[6]; obj *vb[16], *il, *ib, *rtv[8], *dsv, *uav[8], *ouav[8], *blend, *ds, *rs, *q; uint32_t vbs[16], vbo[16], ibf, ibo, topo, sref, nvp, nsc; float bf[4]; float vp[16][6]; int32_t sc[16][4]; uint32_t smask; } C = {.smask = ~0u};
enum { VS, PS, CS, GS, HS, DS };
/* a method may be written under the interface itself or an older version of it (ID3D11Device1 -> ID3D11Device) */
void *w64_native_fn(const char *dll, const char *name);
static void *method(const char *iface, const char *m) {
    char b[64]; snprintf(b, 64, "%s", iface);
    for (;;) { char d[72]; snprintf(d, 72, "%s.dll", b); void *f = w64_native_fn(d, m); if (f) return f; size_t n = strlen(b); if (b[n - 1] < '1' || b[n - 1] > '9' || n < 6) break; if (b[n - 1] > '1') b[n - 1]--; else if (!strncmp(b + n - 2, "11", 2) && n < 7) break; else b[n - 1] = 0; }
    char d[72]; snprintf(d, 72, "%s.dll", iface); if (getenv("W64_MISSING")) fprintf(stderr, "d3d11: no code for %s::%s\n", iface, m); return w64_proc_or_missing(d, m); }
static void **vtfor(const char *iface) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static struct { const char *n; void **v; } cache[128]; pthread_mutex_lock(&mu);
    int i = 0; for (; cache[i].n; i++) if (!strcmp(cache[i].n, iface)) { void **v = cache[i].v; pthread_mutex_unlock(&mu); return v; }
    for (size_t k = 0; k < sizeof vt_all / sizeof *vt_all; k++) if (!strcmp(vt_all[k].iface, iface)) {
        int n = 0; while (vt_all[k].m[n]) n++; void **v = calloc(n, 8); void *w64_trace_method(const char *, const char *, void *);
        for (int j = 0; j < n; j++) v[j] = w64_trace_method(iface, vt_all[k].m[j], method(iface, vt_all[k].m[j]));
        cache[i].v = v; cache[i].n = iface; pthread_mutex_unlock(&mu); return v; }
    fprintf(stderr, "d3d11: no method table for %s\n", iface); abort(); }
static obj *mk(int kind, const char *iface, const char *also) { obj *o = calloc(1, sizeof *o); o->ref = 1; o->kind = kind; o->iface = iface; o->also = also; o->vt = vtfor(iface); return o; }
static WINAPI64 uint32_t c_addref(obj *o) { return __sync_add_and_fetch(&o->ref, 1); }
static void end_enc(void) { if (g_re) { [g_re endEncoding]; [g_re release]; g_re = nil; } }
static WINAPI64 uint32_t c_release(obj *o) {
    uint32_t r = __sync_sub_and_fetch(&o->ref, 1); if (r || o->kind == K_DEV || o->kind == K_CTX || o->kind == K_FACTORY || o->kind == K_ADAPTER) return r;
    [o->buf release]; [o->tex release]; [o->stg release]; [o->dss release]; [o->ss release]; [o->fn release]; [o->cps release]; [o->qcb release]; [o->wcb release]; free(o->shadow);
    if (o->res) c_release(o->res);
    for (int s = 0; s < 6; s++) { stage *g = &C.s[s]; if (g->sh == o) g->sh = 0; for (int i = 0; i < 14; i++) if (g->cb[i] == o) g->cb[i] = 0; for (int i = 0; i < 128; i++) if (g->srv[i] == o) g->srv[i] = 0; for (int i = 0; i < 16; i++) if (g->samp[i] == o) g->samp[i] = 0; }
    for (int i = 0; i < 16; i++) if (C.vb[i] == o) C.vb[i] = 0; for (int i = 0; i < 8; i++) { if (C.rtv[i] == o) C.rtv[i] = 0; if (C.uav[i] == o) C.uav[i] = 0; if (C.ouav[i] == o) C.ouav[i] = 0; }
    obj **one[] = {&C.il, &C.ib, &C.dsv, &C.blend, &C.ds, &C.rs}; for (int i = 0; i < 6; i++) if (*one[i] == o) *one[i] = 0;
    free(o); return 0; }
/* ID3D10Multithread: every call is already serialised by the runtime's own lock */
static WINAPI64 int mt_lock(void *t) { return 1; }
static WINAPI64 uint32_t mt_qi(void *t, const void *i, void **o) { *o = t; return 0; }
static void *mt_vt[] = {mt_qi, mt_lock, mt_lock, mt_lock, mt_lock, mt_lock, mt_lock}; static void *g_mt = mt_vt;
static WINAPI64 uint32_t c_qi(obj *o, const uint8_t *iid, obj **out) {
    if (*(uint32_t *)iid == 0x9b7e4e00) { *out = (obj *)&g_mt; return 0; }
    for (size_t i = 0; i < sizeof iids / sizeof *iids; i++) if (!memcmp(iids[i].g, iid, 16)) {
        char pad[256]; snprintf(pad, 256, " IUnknown %s %s ", o->iface, o->also ? o->also : ""); char w[80]; snprintf(w, 80, " %s ", iids[i].name);
        if (strstr(pad, w)) { c_addref(o); *out = o; return 0; }
        if (o->kind == K_DEV && strstr(iids[i].name, "IDXGIDevice")) { *out = mk(K_DXGIDEV, "IDXGIDevice1", "IDXGIObject IDXGIDevice"); return 0; }
        if (o->kind == K_DXGIDEV && !strcmp(iids[i].name, "ID3D11Device")) { *out = g_device; c_addref(g_device); return 0; }
    }
    /* a refused interface is often why a program quietly gives up on Direct3D 11: name it once */
    static uint32_t said[64]; static int ns; uint32_t h = *(uint32_t *)iid; int seen = 0; for (int i = 0; i < ns; i++) seen |= said[i] == h;
    if (!seen && ns < 64) { said[ns++] = h; const char *nm = "?"; for (size_t i = 0; i < sizeof iids / sizeof *iids; i++) if (!memcmp(iids[i].g, iid, 16)) nm = iids[i].name;
        fprintf(stderr, "d3d11: %s asked for %s {%08x-%04x-%04x-...}, not offered\n", o->iface, nm, h, *(uint16_t *)(iid + 4), *(uint16_t *)(iid + 6)); }
    *out = 0; return E_NOINTERFACE; }
#define M(I, n, ret, ...) W64(I, n, ret, __VA_ARGS__)
#define UNK(I) W64ADDR(I, QueryInterface, c_qi) W64ADDR(I, AddRef, c_addref) W64ADDR(I, Release, c_release)
static WINAPI64 void c_getdev(obj *o, obj **d) { *d = g_device; c_addref(g_device); }
static WINAPI64 uint32_t c_zero(void) { return 0; }
static WINAPI64 uint32_t c_getpriv(void *o, void *g, uint32_t *n, void *d) { if (n) *n = 0; return 0x887a0002u; }
#define CHILD(I) UNK(I) W64ADDR(I, GetDevice, c_getdev) W64ADDR(I, GetPrivateData, c_getpriv) W64ADDR(I, SetPrivateData, c_zero) W64ADDR(I, SetPrivateDataInterface, c_zero)
/* ---- formats */
static fmtinfo fi(uint32_t f, int depth) {
#define F(n, p, b, k) case n: return (fmtinfo){f, 0, MTLPixelFormat##p, b, k};
    if (depth) switch (f) { case 19: case 20: case 44: case 45: case 46: return (fmtinfo){f, 3, MTLPixelFormatDepth32Float_Stencil8, 8, 1}; case 39: case 40: case 41: return (fmtinfo){f, 1, MTLPixelFormatDepth32Float, 4, 1}; case 53: case 54: case 55: case 56: return (fmtinfo){f, 1, MTLPixelFormatDepth16Unorm, 2, 1}; }
    switch (f) {
    F(1, RGBA32Float, 16, 1) F(2, RGBA32Float, 16, 1) F(3, RGBA32Uint, 16, 1) F(4, RGBA32Sint, 16, 1) F(9, RGBA16Float, 8, 1) F(10, RGBA16Float, 8, 1) F(11, RGBA16Unorm, 8, 1) F(12, RGBA16Uint, 8, 1) F(13, RGBA16Snorm, 8, 1) F(14, RGBA16Sint, 8, 1)
    F(15, RG32Float, 8, 1) F(16, RG32Float, 8, 1) F(17, RG32Uint, 8, 1) F(18, RG32Sint, 8, 1) F(20, Depth32Float_Stencil8, 8, 1) F(23, RGB10A2Unorm, 4, 1) F(24, RGB10A2Unorm, 4, 1) F(25, RGB10A2Uint, 4, 1) F(26, RG11B10Float, 4, 1)
    F(27, RGBA8Unorm, 4, 1) F(28, RGBA8Unorm, 4, 1) F(29, RGBA8Unorm_sRGB, 4, 1) F(30, RGBA8Uint, 4, 1) F(31, RGBA8Snorm, 4, 1) F(32, RGBA8Sint, 4, 1) F(33, RG16Float, 4, 1) F(34, RG16Float, 4, 1) F(35, RG16Unorm, 4, 1) F(36, RG16Uint, 4, 1) F(37, RG16Snorm, 4, 1) F(38, RG16Sint, 4, 1)
    F(39, R32Float, 4, 1) F(40, Depth32Float, 4, 1) F(41, R32Float, 4, 1) F(42, R32Uint, 4, 1) F(43, R32Sint, 4, 1) F(45, Depth32Float_Stencil8, 8, 1) F(19, Depth32Float_Stencil8, 8, 1) F(21, Depth32Float_Stencil8, 8, 1) F(22, Depth32Float_Stencil8, 8, 1) F(44, Depth32Float_Stencil8, 8, 1) F(46, Depth32Float_Stencil8, 8, 1) F(47, Depth32Float_Stencil8, 8, 1) F(48, RG8Unorm, 2, 1) F(49, RG8Unorm, 2, 1) F(50, RG8Uint, 2, 1) F(51, RG8Snorm, 2, 1) F(52, RG8Sint, 2, 1)
    F(53, R16Float, 2, 1) F(54, R16Float, 2, 1) F(55, Depth16Unorm, 2, 1) F(56, R16Unorm, 2, 1) F(57, R16Uint, 2, 1) F(58, R16Snorm, 2, 1) F(59, R16Sint, 2, 1) F(60, R8Unorm, 1, 1) F(61, R8Unorm, 1, 1) F(62, R8Uint, 1, 1) F(63, R8Snorm, 1, 1) F(64, R8Sint, 1, 1) F(65, A8Unorm, 1, 1) F(67, RGB9E5Float, 4, 1)
    F(70, BC1_RGBA, 8, 4) F(71, BC1_RGBA, 8, 4) F(72, BC1_RGBA_sRGB, 8, 4) F(73, BC2_RGBA, 16, 4) F(74, BC2_RGBA, 16, 4) F(75, BC2_RGBA_sRGB, 16, 4) F(76, BC3_RGBA, 16, 4) F(77, BC3_RGBA, 16, 4) F(78, BC3_RGBA_sRGB, 16, 4) F(79, BC4_RUnorm, 8, 4) F(80, BC4_RUnorm, 8, 4) F(81, BC4_RSnorm, 8, 4)
    F(82, BC5_RGUnorm, 16, 4) F(83, BC5_RGUnorm, 16, 4) F(84, BC5_RGSnorm, 16, 4) F(87, BGRA8Unorm, 4, 1) F(88, BGRA8Unorm, 4, 1) F(90, BGRA8Unorm, 4, 1) F(91, BGRA8Unorm_sRGB, 4, 1) F(92, BGRA8Unorm, 4, 1) F(93, BGRA8Unorm_sRGB, 4, 1) F(94, BC6H_RGBUfloat, 16, 4) F(95, BC6H_RGBUfloat, 16, 4) F(96, BC6H_RGBFloat, 16, 4) F(97, BC7_RGBAUnorm, 16, 4) F(98, BC7_RGBAUnorm, 16, 4) F(99, BC7_RGBAUnorm_sRGB, 16, 4)
    }
    return (fmtinfo){f, 0, MTLPixelFormatInvalid, 0, 1}; }
static MTLVertexFormat vf(uint32_t f) { switch (f) { case 2: return MTLVertexFormatFloat4; case 3: return MTLVertexFormatUInt4; case 4: return MTLVertexFormatInt4; case 6: return MTLVertexFormatFloat3; case 7: return MTLVertexFormatUInt3; case 8: return MTLVertexFormatInt3; case 10: return MTLVertexFormatHalf4; case 11: return MTLVertexFormatUShort4Normalized; case 12: return MTLVertexFormatUShort4; case 13: return MTLVertexFormatShort4Normalized; case 14: return MTLVertexFormatShort4; case 16: return MTLVertexFormatFloat2; case 17: return MTLVertexFormatUInt2; case 18: return MTLVertexFormatInt2; case 24: return MTLVertexFormatUInt1010102Normalized; case 28: return MTLVertexFormatUChar4Normalized; case 30: return MTLVertexFormatUChar4; case 31: return MTLVertexFormatChar4Normalized; case 32: return MTLVertexFormatChar4; case 34: return MTLVertexFormatHalf2; case 35: return MTLVertexFormatUShort2Normalized; case 36: return MTLVertexFormatUShort2; case 37: return MTLVertexFormatShort2Normalized; case 38: return MTLVertexFormatShort2; case 41: return MTLVertexFormatFloat; case 42: return MTLVertexFormatUInt; case 43: return MTLVertexFormatInt; case 49: return MTLVertexFormatUChar2Normalized; case 50: return MTLVertexFormatUChar2; case 54: return MTLVertexFormatHalf; case 56: return MTLVertexFormatUShortNormalized; case 57: return MTLVertexFormatUShort; case 61: return MTLVertexFormatUCharNormalized; case 62: return MTLVertexFormatUChar; case 87: return MTLVertexFormatUChar4Normalized_BGRA; default: return MTLVertexFormatInvalid; } }
static uint32_t fsize(uint32_t f) { if (f >= 5 && f <= 8) return 12; return fi(f, 0).bpp; }
/* ---- commands */
static id<MTLCommandBuffer> cb(void) { if (!g_cb) g_cb = [[g_q commandBuffer] retain]; return g_cb; }
static void flush(int wait) { end_enc(); if (g_cb) { [g_cb commit]; [g_last release]; g_last = g_cb; g_cb = nil; } if (wait && g_last) { [g_last waitUntilCompleted]; if (g_last.status == MTLCommandBufferStatusError) fprintf(stderr, "d3d11: GPU error: %s\n", g_last.error.localizedDescription.UTF8String); } }
static id<MTLBlitCommandEncoder> blit(void) { end_enc(); return [cb() blitCommandEncoder]; }
static uint32_t mipd(uint32_t v, uint32_t m) { v >>= m; return v ? v : 1; }
static void pitch(const obj *t, uint32_t m, uint32_t *row, uint32_t *rows) { fmtinfo f = fi(t->fmt, t->bind & 0x40); *row = (mipd(t->w, m) + f.blk - 1) / f.blk * f.bpp; *rows = (mipd(t->h, m) + f.blk - 1) / f.blk; }
/* ---- creation */
static uint32_t mkbuffer(const uint32_t *d, void **init, obj **out) {
    if (!out) return 1; obj *o = mk(K_BUF, "ID3D11Buffer", "ID3D11DeviceChild ID3D11Resource"); o->size = d[0]; o->usage = d[1]; o->bind = d[2]; o->cpu = d[3]; o->misc = d[4]; o->stride = d[5];
    o->buf = [g_dev newBufferWithLength:(d[0] + 255) & ~255u options:MTLResourceStorageModeShared]; if (init && init[0]) memcpy(o->buf.contents, init[0], d[0]);
    *out = o; return 0; }
M(ID3D11Device, CreateBuffer, uint32_t, obj *t, const uint32_t *d, void **init, obj **out) { return mkbuffer(d, init, out); }
/* D3D11 creates resources from any thread. A texture's initial data is written through its own command buffer, committed
   at once: the queue runs it before any later frame, and the context's encoder (another thread's) is never touched.
   Sharing it made a loader thread end the render thread's pass and encode into the same buffer: random driver crashes. */
static __thread int t_creating; static __thread id<MTLCommandBuffer> t_last;   /* this thread's last committed upload */
static void upload(obj *o, uint32_t sub, const uint8_t *p, uint32_t rowp, uint32_t slp, const uint32_t *box) {
    uint32_t m = sub % o->mips, a = sub / o->mips; fmtinfo f = fi(o->fmt, o->bind & 0x40); uint32_t x = box ? box[0] : 0, y = box ? box[1] : 0, z = box ? box[2] : 0, w = box ? box[3] - x : mipd(o->w, m), h = box ? box[4] - y : mipd(o->h, m), d = box ? box[5] - z : o->dim == 3 ? mipd(o->d, m) : 1;
    uint32_t row = (w + f.blk - 1) / f.blk * f.bpp, rows = (h + f.blk - 1) / f.blk; id<MTLBuffer> b = [g_dev newBufferWithLength:(NSUInteger)row * rows * d options:MTLResourceStorageModeShared];
    /* a loader thread can have many uploads in flight, each holding its staging buffer until the GPU runs it, and then a
       large staging buffer is refused (FFXIV: three 4 MB BC7 textures lost). Wait for this thread's last upload, try
       again, and if that still fails send the rows in two halves. */
    if (!b && o->tex && t_last) { [t_last waitUntilCompleted]; [t_last release]; t_last = nil; b = [g_dev newBufferWithLength:(NSUInteger)row * rows * d options:MTLResourceStorageModeShared]; }
    if (!b && o->tex && rows > 1 && o->tex.pixelFormat != MTLPixelFormatDepth32Float_Stencil8) { uint32_t hr = rows / 2, bx[6] = {x, y, z, x + w, y + hr * f.blk, z + d}; upload(o, sub, p, rowp, slp, bx);
        bx[1] = y + hr * f.blk; bx[4] = y + h; upload(o, sub, p + (size_t)hr * rowp, rowp, slp, bx); return; }
    if (!b || !o->tex) { fprintf(stderr, "d3d11: upload skipped: format %u %ux%ux%u, bytes %u, texture %s\n", o->fmt, w, h, d, row * rows * d, o->tex ? "ok" : "MISSING"); [b release]; return; }
    if (o->tex.pixelFormat != MTLPixelFormatDepth32Float_Stencil8) for (uint32_t k = 0; k < d; k++) for (uint32_t r = 0; r < rows; r++) memcpy((uint8_t *)b.contents + (NSUInteger)(k * rows + r) * row, p + (size_t)k * slp + (size_t)r * rowp, row);
    if (o->tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
        /* depth+stencil storage takes only a depth plane of floats (Metal refuses a plain copy; the driver crashed on one).
           D24S8 data (formats 44-47) is 4 bytes a texel: 24-bit depth scaled to float. 32-bit depth formats (19-22) carry
           the float in the first 4 of 8 bytes. Stencil initial data is dropped. */
        int d24 = o->fmt >= 44 && o->fmt <= 47; uint32_t sb = d24 ? 4 : 8; [b release]; b = [g_dev newBufferWithLength:(NSUInteger)w * h * d * 4 options:MTLResourceStorageModeShared]; float *df = b.contents;
        for (uint32_t k = 0; k < d; k++) for (uint32_t r = 0; r < h; r++) for (uint32_t c = 0; c < w; c++) { const uint8_t *q = p + (size_t)k * slp + (size_t)r * rowp + (size_t)c * sb;
            df[((size_t)k * h + r) * w + c] = d24 ? (float)(*(const uint32_t *)q & 0xffffff) / 16777215.0f : *(const float *)q; }
        row = w * 4; rows = h;
        /* NVK writes a depth image from a buffer by drawing, and that draw crashes inside a blit pass. Starting depth is
           almost always one value everywhere: set it with a clear instead (what a Windows driver does too). */
        size_t nf = (size_t)w * h * d, i = 1; while (i < nf && df[i] == df[0]) i++;
        if (i == nf && !box) { float v = df[0]; [b release]; id<MTLCommandBuffer> uc = t_creating ? [g_q commandBuffer] : nil; if (!uc) end_enc();
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor]; rp.depthAttachment.texture = o->tex; rp.depthAttachment.level = m; rp.depthAttachment.slice = a;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = v; rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.stencilAttachment.texture = o->tex; rp.stencilAttachment.level = m; rp.stencilAttachment.slice = a; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [(uc ? uc : cb()) renderCommandEncoderWithDescriptor:rp]; [re endEncoding]; if (uc) [uc commit]; return; }
        static int said; if (!said++) fprintf(stderr, "d3d11: depth initial data that is not one value is not uploaded (format %u)\n", o->fmt);
        [b release]; return;
    }
    static int ul = -1; if (ul < 0) ul = getenv("W64_UPLOADLOG") != 0; if (ul) fprintf(stderr, "d3d11: upload fmt %u -> mtl %lu, %ux%ux%u level %u slice %u, row %u; texture %lux%lu, %lu levels, %lu slices\n", o->fmt, (unsigned long)o->tex.pixelFormat, w, h, d, m, a, row, (unsigned long)o->tex.width, (unsigned long)o->tex.height, (unsigned long)o->tex.mipmapLevelCount, (unsigned long)o->tex.arrayLength);
    id<MTLCommandBuffer> uc = t_creating ? [g_q commandBuffer] : nil; id<MTLBlitCommandEncoder> e = uc ? [uc blitCommandEncoder] : blit(); MTLBlitOption op = o->tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
    [e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:(NSUInteger)row * rows sourceSize:MTLSizeMake(w, h, d) toTexture:o->tex destinationSlice:a destinationLevel:m destinationOrigin:MTLOriginMake(x, y, z) options:op]; [e endEncoding]; if (uc) { [uc commit]; [t_last release]; t_last = [uc retain]; } [b release]; }
static uint32_t mktex(int dim, uint32_t w, uint32_t h, uint32_t dep, uint32_t mips, uint32_t arr, uint32_t fmt, uint32_t samp, uint32_t usage, uint32_t bind, uint32_t cpu, uint32_t misc, uint64_t *init, obj **out) {
    fmtinfo f = fi(fmt, bind & 0x40); if (f.pf == MTLPixelFormatInvalid) { fprintf(stderr, "d3d11: texture format %u not handled\n", fmt); return E_INVALIDARG; }
    uint32_t mx = w > h ? w : h; if (dim == 3 && dep > mx) mx = dep; uint32_t full = 32 - __builtin_clz(mx); if (!mips) mips = full; if (!out) return 1;
    static const char *const nm[] = {0, "ID3D11Texture1D", "ID3D11Texture2D", "ID3D11Texture3D"}; obj *o = mk(K_TEX, nm[dim], "ID3D11DeviceChild ID3D11Resource");
    o->w = w; o->h = h; o->d = dep; o->mips = mips; o->arr = arr; o->fmt = fmt; o->samples = samp ? samp : 1; o->dim = dim; o->usage = usage; o->bind = bind; o->cpu = cpu; o->misc = misc;
    if (usage == 3 || usage == 2) { uint32_t n = 0; for (uint32_t a = 0; a < arr; a++) for (uint32_t m = 0; m < mips; m++) { uint32_t r, rs; pitch(o, m, &r, &rs); r = (r + 255) & ~255u; o->stgpitch[m] = r; if (a * mips + m < 512) o->stgoff[a * mips + m] = n; n += r * rs * (dim == 3 ? mipd(dep, m) : 1); } o->stg = [g_dev newBufferWithLength:n options:MTLResourceStorageModeShared]; }
    if (usage == 3) { if (init) for (uint32_t s = 0; s < arr * mips; s++) { uint32_t r, rs; pitch(o, s % mips, &r, &rs); for (uint32_t y = 0; y < rs; y++) memcpy((uint8_t *)o->stg.contents + o->stgoff[s] + y * o->stgpitch[s % mips], (uint8_t *)init[2*s] + y * (uint32_t)init[2*s+1], r); } *out = o; return 0; }
    MTLTextureDescriptor *t = [MTLTextureDescriptor new]; t.pixelFormat = f.pf; t.width = w; t.height = h; t.mipmapLevelCount = mips; t.storageMode = MTLStorageModePrivate; t.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView | (bind & 0x60 ? MTLTextureUsageRenderTarget : 0) | (bind & 0x80 ? MTLTextureUsageShaderWrite : 0); if ((bind & 0x80) && (f.pf == MTLPixelFormatR32Uint || f.pf == MTLPixelFormatR32Sint)) { if (@available(macOS 14.0, *)) t.usage |= MTLTextureUsageShaderAtomic; }
    if (misc & 1 && f.blk == 1) t.usage |= MTLTextureUsageRenderTarget;
    if (dim == 3) { t.textureType = MTLTextureType3D; t.depth = dep; } else if (misc & 4) { t.textureType = arr > 6 ? MTLTextureTypeCubeArray : MTLTextureTypeCube; t.arrayLength = arr > 6 ? arr / 6 : 1; } else if (samp > 1) { t.textureType = arr > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample; t.sampleCount = samp; t.arrayLength = arr; } else if (arr > 1) { t.textureType = MTLTextureType2DArray; t.arrayLength = arr; } else t.textureType = MTLTextureType2D;
    o->tex = [g_dev newTextureWithDescriptor:t]; [t release]; if (!o->tex) return E_FAIL;
    if (init) { t_creating = 1; for (uint32_t s = 0; s < arr * mips; s++) if (init[2*s]) upload(o, s, (void *)init[2*s], (uint32_t)init[2*s+1], init[2*s+1] >> 32, 0); t_creating = 0; }
    *out = o; return 0; }
M(ID3D11Device, CreateTexture2D, uint32_t, obj *t, const uint32_t *d, uint64_t *i, obj **o) { return mktex(2, d[0], d[1], 1, d[2], d[3], d[4], d[5], d[7], d[8], d[9], d[10], i, o); }
M(ID3D11Device, CreateTexture1D, uint32_t, obj *t, const uint32_t *d, uint64_t *i, obj **o) { return mktex(1, d[0], 1, 1, d[1], d[2], d[3], 1, d[4], d[5], d[6], d[7], i, o); }
M(ID3D11Device, CreateTexture3D, uint32_t, obj *t, const uint32_t *d, uint64_t *i, obj **o) { return mktex(3, d[0], d[1], d[2], d[3], 1, d[4], 1, d[5], d[6], d[7], d[8], i, o); }
static obj *view(int kind, const char *iface, obj *r) { obj *o = mk(kind, iface, "ID3D11DeviceChild ID3D11View"); o->res = r; c_addref(r); return o; }
static id<MTLTexture> tview(obj *r, uint32_t fmt, MTLTextureType ty, uint32_t m, uint32_t nm, uint32_t s, uint32_t ns) {
    MTLPixelFormat pf = r->bind & 0x40 ? r->tex.pixelFormat : fi(fmt, 0).pf; if (pf == MTLPixelFormatInvalid) pf = r->tex.pixelFormat;
    if (r->bind & 0x40 && (fmt == 47 || fmt == 22)) pf = MTLPixelFormatX32_Stencil8;
    if (pf == r->tex.pixelFormat && ty == r->tex.textureType && !m && nm == r->mips && !s && ns == r->arr) return [r->tex retain];
    return [r->tex newTextureViewWithPixelFormat:pf textureType:ty levels:NSMakeRange(m, nm) slices:NSMakeRange(s, ns)]; }
/* what a view made without a description describes: the whole resource */
static void defdesc(obj *o, obj *r, uint32_t f, int srv) { o->desc[0] = f; if (r->kind == K_BUF) { o->desc[1] = 1; o->desc[3] = r->size / (r->stride ? r->stride : 4); return; } int ms = r->samples > 1, ar = r->arr > 1; uint32_t ds = r->dim; if (srv) { o->desc[1] = r->dim == 3 ? 8 : r->misc & 4 ? (r->arr > 6 ? 10 : 9) : r->dim == 1 ? 2 + ar : ms ? 6 + ar : 4 + ar; o->desc[2] = 0; o->desc[3] = r->mips; o->desc[5] = r->misc & 4 ? r->arr / 6 : r->arr; } else { o->desc[1] = r->dim == 3 ? 8 : r->dim == 1 ? 2 + ar : ms ? 6 + ar : 4 + ar; o->desc[4] = r->dim == 3 ? r->d : r->arr; } }
M(ID3D11Device, CreateShaderResourceView, uint32_t, obj *t, obj *r, const uint32_t *d, obj **out) {
    if (!out) return 1; obj *o = view(K_SRV, "ID3D11ShaderResourceView", r); uint32_t dim = d ? d[1] : 0, f = d && d[0] ? d[0] : r->fmt; o->vfmt = f; if (d) memcpy(o->desc, d, 24); else defdesc(o, r, f, 1);
    if (r->kind == K_BUF) { o->first = d ? d[2] : 0; o->num = d ? d[3] : r->size / (r->stride ? r->stride : 4); o->vdim = 1;
        if (f && !(r->misc & 0x60)) { fmtinfo q = fi(f, 0); MTLTextureDescriptor *td = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:q.pf width:o->num resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead]; o->tex = [r->buf newTextureWithDescriptor:td offset:(NSUInteger)o->first * q.bpp bytesPerRow:((NSUInteger)o->num * q.bpp + 255) & ~255ul]; }
        *out = o; return 0; }
    uint32_t m = 0, nm = r->mips, s = 0, ns = r->arr; MTLTextureType ty = r->tex.textureType;
    if (d) { m = d[2]; nm = d[3]; switch (dim) { case 2: case 4: ty = MTLTextureType2D; ns = 1; break; case 3: case 5: ty = MTLTextureType2DArray; s = d[4]; ns = d[5]; break; case 6: m = 0; nm = 1; break; case 7: m = 0; nm = 1; s = d[2]; ns = d[3]; break; case 8: ty = MTLTextureType3D; ns = 1; break; case 9: ty = MTLTextureTypeCube; ns = 6; break; case 10: ty = MTLTextureTypeCubeArray; s = d[4]; ns = d[5] * 6; break; } }
    if (nm == ~0u) nm = r->mips - m; if (ns == ~0u) ns = r->arr - s; o->vmip = m; o->vdim = dim; o->tex = tview(r, f, ty, m, nm, s, ns); if (!o->tex) return E_FAIL; *out = o; return 0; }
M(ID3D11Device, CreateUnorderedAccessView, uint32_t, obj *t, obj *r, const uint32_t *d, obj **out) {
    if (!out) return 1; obj *o = view(K_UAV, "ID3D11UnorderedAccessView", r); uint32_t f = d && d[0] ? d[0] : r->fmt; o->vfmt = f; if (d) memcpy(o->desc, d, 20); else defdesc(o, r, f, 0);
    if (r->kind == K_BUF) { o->first = d ? d[2] : 0; o->num = d ? d[3] : r->size / (r->stride ? r->stride : 4); if (f && !(r->misc & 0x60)) { fmtinfo q = fi(f, 0); MTLTextureDescriptor *td = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:q.pf width:o->num resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite]; o->tex = [r->buf newTextureWithDescriptor:td offset:(NSUInteger)o->first * q.bpp bytesPerRow:((NSUInteger)o->num * q.bpp + 255) & ~255ul]; } *out = o; return 0; }
    uint32_t m = d ? d[2] : 0, s = 0, ns = r->arr; MTLTextureType ty = r->tex.textureType; if (d && d[1] == 4) { ty = MTLTextureType2D; ns = 1; } if (d && d[1] == 5) { ty = MTLTextureType2DArray; s = d[3]; ns = d[4]; } o->vmip = m; o->tex = tview(r, f, ty, m, 1, s, ns); *out = o; return o->tex ? 0 : E_FAIL; }
M(ID3D11Device, CreateRenderTargetView, uint32_t, obj *t, obj *r, const uint32_t *d, obj **out) {
    if (!out) return 1; obj *o = view(K_RTV, "ID3D11RenderTargetView", r); o->vfmt = d && d[0] ? d[0] : r->fmt; o->vcount = r->arr; if (d) memcpy(o->desc, d, 20); else defdesc(o, r, o->vfmt, 0);
    if (d) { uint32_t dim = d[1]; if (dim == 4 || dim == 2) { o->vmip = d[2]; o->vcount = 1; } if (dim == 5 || dim == 3) { o->vmip = d[2]; o->vslice = d[3]; o->vcount = d[4]; } if (dim == 7) { o->vslice = d[2]; o->vcount = d[3]; } if (dim == 8) { o->vmip = d[2]; o->vslice = d[3]; o->vcount = d[4]; } }
    if (r->dim == 3 && (!d || o->vcount == ~0u)) o->vcount = mipd(r->d, o->vmip) - o->vslice; if (o->vcount == ~0u) o->vcount = r->arr - o->vslice; o->tex = tview(r, o->vfmt, r->tex.textureType, 0, r->mips, 0, r->arr); *out = o; return o->tex ? 0 : E_FAIL; }
M(ID3D11Device, CreateDepthStencilView, uint32_t, obj *t, obj *r, const uint32_t *d, obj **out) {
    if (!out) return 1; obj *o = view(K_DSV, "ID3D11DepthStencilView", r); o->vfmt = d && d[0] ? d[0] : r->fmt; o->vcount = 1; if (d) { if (d[1] == 3) o->vmip = d[3]; if (d[1] == 4) { o->vmip = d[3]; o->vslice = d[4]; o->vcount = d[5]; } if (d[1] == 6) { o->vslice = d[3]; o->vcount = d[4]; } } o->tex = [r->tex retain]; *out = o; return 0; }
/* ---- shaders: found by the hash of their bytecode */
static uint64_t fnv(const uint8_t *p, uint64_t n) { uint64_t h = 0xcbf29ce484222325ull; while (n--) { h ^= *p++; h *= 0x100000001b3ull; } return h; }
/* A shader the app's library lacks is made the first time the program creates it: its bytecode goes to the learn
   folder beside the app, the converter's shader tool (Contents/Helpers/dxshader, left in the app by the converter)
   rewrites it to Metal source, and the system compiles that. The program holds no shader rewriter. */
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
extern char **environ;
/* the helper runs once for the whole session (dxone.py --serve): one request line out, one answer line back */
static pthread_mutex_t g_helper_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_helper_in, *g_helper_out; static int g_helper_dead;
static int helper_ask(const char *tool, const char *src, const char *base, const char *gs) {
    pthread_mutex_lock(&g_helper_lock);
    if (!g_helper_in && !g_helper_dead) {
        int to[2], from[2]; posix_spawn_file_actions_t fa; pid_t pid;
        if (pipe(to) || pipe(from)) { g_helper_dead = 1; pthread_mutex_unlock(&g_helper_lock); return 0; }
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, to[0], 0); posix_spawn_file_actions_adddup2(&fa, from[1], 1);
        posix_spawn_file_actions_addclose(&fa, to[1]); posix_spawn_file_actions_addclose(&fa, from[0]);
        char *argv[] = {(char *)tool, "--serve", 0};
        int e = posix_spawn(&pid, tool, &fa, 0, argv, environ); posix_spawn_file_actions_destroy(&fa);
        close(to[0]); close(from[1]);
        if (e) { close(to[1]); close(from[0]); g_helper_dead = 1; }
        else { g_helper_in = fdopen(to[1], "w"); g_helper_out = fdopen(from[0], "r"); signal(SIGPIPE, SIG_IGN); }
    }
    int ok = 0; char ans[512];
    if (g_helper_in && fprintf(g_helper_in, "%s\t%s%s%s\n", src, base, gs ? "\t" : "", gs ? gs : "") > 0 && !fflush(g_helper_in)
            && fgets(ans, sizeof ans, g_helper_out)) {
        ok = !strncmp(ans, "ok", 2);
        if (!ok) fprintf(stderr, "d3d11: shader helper: %s", ans);
    } else if (g_helper_in) {             /* the helper ended: say so once and make no more shaders */
        fprintf(stderr, "d3d11: the shader helper stopped\n"); fclose(g_helper_in); fclose(g_helper_out); g_helper_in = 0; g_helper_dead = 1;
    }
    pthread_mutex_unlock(&g_helper_lock); return ok;
}
static void made_shader(const char *name, const void *code, uint64_t n, const void *gs, uint64_t gn, const char *gsname, id<MTLFunction> *fn, id *bi) {
    const char *dir = getenv("W64_LEARN_DIR"); if (!dir) return;
    NSString *tool = [[NSBundle mainBundle].bundlePath stringByAppendingPathComponent:@"Contents/Helpers/dxshader"]; if (access(tool.fileSystemRepresentation, X_OK)) return;
    char base[1100], p[1200], g[1200] = ""; snprintf(base, sizeof base, "%s/%s", dir, name);
    snprintf(p, sizeof p, "%s.json", base);
    if (access(p, R_OK)) {
        snprintf(p, sizeof p, "%s.dxbc", base); if (access(p, R_OK)) { FILE *f = fopen(p, "wb"); if (!f) return; fwrite(code, 1, n, f); fclose(f); }
        if (gs) { snprintf(g, sizeof g, "%s/%s.dxbc", dir, gsname); if (access(g, R_OK)) { FILE *f = fopen(g, "wb"); if (!f) return; fwrite(gs, 1, gn, f); fclose(f); } }
        if (!helper_ask(tool.fileSystemRepresentation, p, base, gs ? g : 0)) return;
    }
    NSData *j = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s.json", base]]; if (!j) return;
    *bi = [[NSJSONSerialization JSONObjectWithData:j options:0 error:nil] retain];
    NSString *src = [NSString stringWithContentsOfFile:[NSString stringWithFormat:@"%s.metal", base] encoding:NSUTF8StringEncoding error:nil]; if (!src) return;
    MTLCompileOptions *o = [[MTLCompileOptions new] autorelease]; o.fastMathEnabled = NO; NSError *e = nil;
    id<MTLLibrary> l = [g_dev newLibraryWithSource:src options:o error:&e]; *fn = [l newFunctionWithName:[NSString stringWithUTF8String:name]]; [l release];
    if (!*fn) fprintf(stderr, "d3d11: shader source %s did not compile: %s\n", name, e.localizedDescription.UTF8String ?: "no such function");
}
/* A program may create thousands of shaders it never draws with, so one the library lacks is made only when it is
   first bound for drawing. */
static void need(obj *o) {
    if (!o || !o->lazy) return; o->lazy = 0;
    made_shader(o->name, o->code, o->ncode, 0, 0, 0, &o->fn, &o->bi);
    if (!o->fn && !o->bi) { fprintf(stderr, "d3d11: MISSING SHADER %s\n", o->name); return; }
    if (o->fn && !strncmp(o->name, "cs_", 3)) { NSError *e = nil; o->cps = [g_dev newComputePipelineStateWithFunction:o->fn error:&e]; if (!o->cps) fprintf(stderr, "d3d11: %s: %s\n", o->name, e.localizedDescription.UTF8String); }
}
static uint32_t mkshader(const char *k, const char *iface, const void *code, uint64_t n, obj **out) {
    if (!out) return 1; obj *o = mk(K_SH, iface, "ID3D11DeviceChild"); snprintf(o->name, 40, "%s_%016llx", k, fnv(code, n)); NSString *s = [NSString stringWithUTF8String:o->name];
    o->code = memcpy(malloc(n), code, n); o->ncode = n; o->fn = [g_lib newFunctionWithName:s]; o->bi = [g_bind[s] retain];
    if (!o->fn && !o->bi) { o->lazy = 1; *out = o; return 0; }   /* not in the library: made when first bound (need) */
    if (!o->fn && !o->bi) { fprintf(stderr, "d3d11: MISSING SHADER %s\n", o->name); const char *dir = getenv("W64_LEARN_DIR"); if (dir) { char p[1024]; snprintf(p, 1024, "%s/%s.dxbc", dir, o->name); FILE *f = fopen(p, "wb"); if (f) { fwrite(code, 1, n, f); fclose(f); } } }
    else if (o->fn && !strcmp(k, "cs")) { NSError *e = nil; o->cps = [g_dev newComputePipelineStateWithFunction:o->fn error:&e]; if (!o->cps) fprintf(stderr, "d3d11: %s: %s\n", o->name, e.localizedDescription.UTF8String); }
    *out = o; return 0; }
M(ID3D11Device, CreateVertexShader, uint32_t, obj *t, const void *c, uint64_t n, void *l, obj **o) { return mkshader("vs", "ID3D11VertexShader", c, n, o); }
M(ID3D11Device, CreatePixelShader, uint32_t, obj *t, const void *c, uint64_t n, void *l, obj **o) { return mkshader("ps", "ID3D11PixelShader", c, n, o); }
M(ID3D11Device, CreateComputeShader, uint32_t, obj *t, const void *c, uint64_t n, void *l, obj **o) { return mkshader("cs", "ID3D11ComputeShader", c, n, o); }
M(ID3D11Device, CreateGeometryShader, uint32_t, obj *t, const void *c, uint64_t n, void *l, obj **o) { return mkshader("gs", "ID3D11GeometryShader", c, n, o); }
M(ID3D11Device, CreateHullShader, uint32_t, obj *t, const void *c, uint64_t n, void *l, obj **o) { return mkshader("hs", "ID3D11HullShader", c, n, o); }
M(ID3D11Device, CreateDomainShader, uint32_t, obj *t, const void *c, uint64_t n, void *l, obj **o) { return mkshader("ds", "ID3D11DomainShader", c, n, o); }
M(ID3D11Device, CreateInputLayout, uint32_t, obj *t, const uint8_t *d, uint32_t n, const void *c, uint64_t cn, obj **out) {
    if (!out) return 1; obj *o = mk(K_IL, "ID3D11InputLayout", "ID3D11DeviceChild"); uint32_t off[16] = {0};
    for (uint32_t i = 0; i < n && i < 32; i++, d += 32) { const uint32_t *u = (void *)d; snprintf(o->el[i].sem, 32, "%s", *(char **)d); o->el[i].idx = u[2]; o->el[i].fmt = u[3]; o->el[i].slot = u[4]; uint32_t a = u[5], z = fsize(u[3]); if (a == ~0u) { a = off[u[4]]; uint32_t al = z < 4 ? z : 4; a = (a + al - 1) & ~(al - 1); } o->el[i].off = a; off[u[4] & 15] = a + z; o->el[i].cls = u[6]; o->el[i].step = u[7]; o->nel++; }
    *out = o; return 0; }
static uint32_t mkstate(int k, const char *iface, const void *d, int n, obj **out) { if (!out) return 1; obj *o = mk(k, iface, "ID3D11DeviceChild"); memcpy(o->st, d, n); *out = o; return 0; }
M(ID3D11Device, CreateBlendState, uint32_t, obj *t, const void *d, obj **o) { return mkstate(K_BLEND, "ID3D11BlendState", d, 264, o); }
M(ID3D11Device, CreateRasterizerState, uint32_t, obj *t, const void *d, obj **o) { return mkstate(K_RS, "ID3D11RasterizerState", d, 40, o); }
static MTLCompareFunction cmpf(uint32_t f) { return f ? (MTLCompareFunction)(f - 1) : MTLCompareFunctionAlways; }
static MTLStencilOperation sop(uint32_t o) { static const MTLStencilOperation t[] = {0, MTLStencilOperationKeep, MTLStencilOperationZero, MTLStencilOperationReplace, MTLStencilOperationIncrementClamp, MTLStencilOperationDecrementClamp, MTLStencilOperationInvert, MTLStencilOperationIncrementWrap, MTLStencilOperationDecrementWrap}; return t[o & 15]; }
static id<MTLDepthStencilState> mkds(const uint32_t *d) {
    MTLDepthStencilDescriptor *p = [[MTLDepthStencilDescriptor new] autorelease]; p.depthCompareFunction = d[0] ? cmpf(d[2]) : MTLCompareFunctionAlways; p.depthWriteEnabled = d[0] && d[1];
    if (d[3]) for (int b = 0; b < 2; b++) { const uint32_t *q = d + 5 + 4 * b; MTLStencilDescriptor *s = [[MTLStencilDescriptor new] autorelease]; s.readMask = d[4] & 255; s.writeMask = d[4] >> 8 & 255; s.stencilFailureOperation = sop(q[0]); s.depthFailureOperation = sop(q[1]); s.depthStencilPassOperation = sop(q[2]); s.stencilCompareFunction = cmpf(q[3]); if (b) p.backFaceStencil = s; else p.frontFaceStencil = s; }
    return [g_dev newDepthStencilStateWithDescriptor:p]; }
M(ID3D11Device, CreateDepthStencilState, uint32_t, obj *t, const uint32_t *d, obj **o) { uint32_t r = mkstate(K_DS, "ID3D11DepthStencilState", d, 52, o); if (!r) (*o)->dss = mkds(d); return r; }
M(ID3D11Device, CreateSamplerState, uint32_t, obj *t, const uint32_t *d, obj **out) {
    uint32_t r = mkstate(K_SAMP, "ID3D11SamplerState", d, 52, out); if (r) return r; const float *f = (void *)d; MTLSamplerDescriptor *s = [[MTLSamplerDescriptor new] autorelease];
    s.mipFilter = d[0] & 1 ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest; s.magFilter = d[0] & 4 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest; s.minFilter = d[0] & 0x10 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest; if (d[0] & 0x40) s.maxAnisotropy = d[5] ? d[5] : 1;
    static const MTLSamplerAddressMode a[] = {0, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToBorderColor, MTLSamplerAddressModeMirrorClampToEdge}; s.sAddressMode = a[d[1] & 7]; s.tAddressMode = a[d[2] & 7]; s.rAddressMode = a[d[3] & 7];
    if (d[0] & 0x80) s.compareFunction = cmpf(d[6]); s.borderColor = f[10] > .5f ? (f[7] > .5f ? MTLSamplerBorderColorOpaqueWhite : MTLSamplerBorderColorOpaqueBlack) : MTLSamplerBorderColorTransparentBlack; s.lodMinClamp = f[11] > 0 ? f[11] : 0; s.lodMaxClamp = f[12] > s.lodMinClamp ? f[12] : s.lodMinClamp; (*out)->ss = [g_dev newSamplerStateWithDescriptor:s]; return 0; }
M(ID3D11Device, CreateQuery, uint32_t, obj *t, const uint32_t *d, obj **o) { if (!o) return 1; *o = mk(K_QUERY, "ID3D11Query", "ID3D11DeviceChild ID3D11Asynchronous"); (*o)->qtype = d[0]; return 0; }
/* query results by type (D3D11_QUERY): event 4, occlusion 8, timestamp 8, disjoint 16, pipeline statistics 88, predicates 4, stream-out statistics 16 */
M(ID3D11Query, GetDataSize, uint32_t, obj *q) { uint32_t t = q->qtype; return t == 0 || t == 5 || t == 7 || (t >= 9 && t % 2) ? 4 : t == 1 || t == 2 ? 8 : t == 4 ? 88 : 16; }
M(ID3D11Query, GetDesc, void, obj *q, uint32_t *d) { d[0] = q->qtype; d[1] = 0; }
/* D3D11_DEPTH_STENCIL_VIEW_DESC: format, dimension (2D = 3, 2D array = 4, 2DMS = 5), flags, then mip / first slice / count */
M(ID3D11DepthStencilView, GetDesc, void, obj *v, uint32_t *d) { memset(d, 0, 24); d[0] = v->vfmt; int arr = v->vcount > 1; d[1] = arr ? 4 : 3; d[3] = v->vmip; if (arr) { d[4] = v->vslice; d[5] = v->vcount; } }
M(ID3D11Device, CreatePredicate, uint32_t, obj *t, const uint32_t *d, obj **o) { if (!o) return 1; *o = mk(K_QUERY, "ID3D11Predicate", "ID3D11DeviceChild ID3D11Asynchronous ID3D11Query"); (*o)->qtype = d[0]; return 0; }
M(ID3D11Device, CheckFormatSupport, uint32_t, obj *t, uint32_t f, uint32_t *o) { fmtinfo q = fi(f, 0); int vx = vf(f) != MTLVertexFormatInvalid; if (q.pf == MTLPixelFormatInvalid && !vx) { *o = 0; return E_FAIL; } int dep = f == 20 || f == 40 || f == 45 || f == 55; *o = (vx ? 2 : 0) | (q.pf ? 0x70 | 0x100 | 0x200 | 0x400 | 0x800 : 0) | (dep ? 0x10000 : q.blk == 1 && q.pf ? 0x4000 | 0x8000 | 0x200000 | 0x400000 | 0x1000 : 0) | (f == 57 || f == 42 ? 4 : 0) | 0x800000; return 0; }
M(ID3D11Device, CheckMultisampleQualityLevels, uint32_t, obj *t, uint32_t f, uint32_t n, uint32_t *o) { *o = n && [g_dev supportsTextureSampleCount:n] && fi(f, 0).pf ? 1 : 0; return 0; }
M(ID3D11Device, CheckFeatureSupport, uint32_t, obj *t, uint32_t f, void *d, uint32_t n) { memset(d, 0, n); if (f == 4) ((uint32_t *)d)[0] = 1;
    /* D3D11_OPTIONS: ConstantBufferOffsetting (field 7; *SetConstantBuffers1 keeps the offsets). Qt Quick's smoke test refuses D3D11 without it */
    if (f == 5 && n >= 32) ((uint32_t *)d)[7] = 1;
    return 0; }
M(ID3D11Device, GetFeatureLevel, uint32_t, obj *t) { return 0xb000; }
M(ID3D11Device, GetCreationFlags, uint32_t, obj *t) { return 0; }
M(ID3D11Device, GetDeviceRemovedReason, uint32_t, obj *t) { return 0; }
M(ID3D11Device, SetExceptionMode, uint32_t, obj *t, uint32_t f) { return 0; }
M(ID3D11Device, GetExceptionMode, uint32_t, obj *t) { return 0; }
M(ID3D11Device, GetImmediateContext, void, obj *t, obj **o) { *o = g_ctx; c_addref(g_ctx); }
M(ID3D11Buffer, GetDesc, void, obj *o, uint32_t *d) { uint32_t v[] = {o->size, o->usage, o->bind, o->cpu, o->misc, o->stride}; memcpy(d, v, 24); }
M(ID3D11Texture2D, GetDesc, void, obj *o, uint32_t *d) { uint32_t v[] = {o->w, o->h, o->mips, o->arr, o->fmt, o->samples, 0, o->usage, o->bind, o->cpu, o->misc}; memcpy(d, v, 44); }
M(ID3D11Texture3D, GetDesc, void, obj *o, uint32_t *d) { uint32_t v[] = {o->w, o->h, o->d, o->mips, o->fmt, o->usage, o->bind, o->cpu, o->misc}; memcpy(d, v, 36); }
static WINAPI64 void r_type(obj *o, uint32_t *t) { *t = o->kind == K_BUF ? 1 : o->dim + 1; }
static WINAPI64 void v_res(obj *o, obj **r) { *r = o->res; c_addref(o->res); }
#define RESO(I) CHILD(I) W64ADDR(I, GetType, r_type) W64ADDR(I, SetEvictionPriority, c_zero) W64ADDR(I, GetEvictionPriority, c_zero)
#define VIEWO(I) CHILD(I) W64ADDR(I, GetResource, v_res)
UNK(ID3D11Device) RESO(ID3D11Buffer) RESO(ID3D11Texture1D) RESO(ID3D11Texture2D) RESO(ID3D11Texture3D) VIEWO(ID3D11ShaderResourceView) VIEWO(ID3D11RenderTargetView) VIEWO(ID3D11DepthStencilView) VIEWO(ID3D11UnorderedAccessView)
CHILD(ID3D11VertexShader) CHILD(ID3D11PixelShader) CHILD(ID3D11ComputeShader) CHILD(ID3D11GeometryShader) CHILD(ID3D11HullShader) CHILD(ID3D11DomainShader) CHILD(ID3D11InputLayout) CHILD(ID3D11BlendState) CHILD(ID3D11DepthStencilState) CHILD(ID3D11RasterizerState) CHILD(ID3D11SamplerState) CHILD(ID3D11Query) CHILD(ID3D11Predicate) CHILD(ID3D11DeviceContext)
W64ADDR(ID3D11Device, GetPrivateData, c_getpriv) W64ADDR(ID3D11Device, SetPrivateData, c_zero)
/* ---- context */
#define X(n, ret, ...) M(ID3D11DeviceContext, n, ret, obj *self, __VA_ARGS__)
#define STAGE(P, S) \
 X(P##SetShader, void, obj *s, void *ci, uint32_t n) { need(s); C.s[S].sh = s; } \
 X(P##SetConstantBuffers, void, uint32_t f, uint32_t n, obj *const *b) { for (uint32_t i = 0; i < n && f + i < 14; i++) { C.s[S].cb[f + i] = b ? b[i] : 0; C.s[S].cbo[f + i] = 0; } } \
 X(P##SetConstantBuffers1, void, uint32_t f, uint32_t n, obj *const *b, const uint32_t *fc, const uint32_t *nc) { for (uint32_t i = 0; i < n && f + i < 14; i++) { C.s[S].cb[f + i] = b ? b[i] : 0; C.s[S].cbo[f + i] = fc ? fc[i] : 0; } } \
 X(P##GetConstantBuffers, void, uint32_t f, uint32_t n, obj **b) { for (uint32_t i = 0; i < n; i++) { b[i] = f + i < 14 ? C.s[S].cb[f + i] : 0; if (b[i]) c_addref(b[i]); } } \
 X(P##GetConstantBuffers1, void, uint32_t f, uint32_t n, obj **b, uint32_t *fc, uint32_t *nc) { for (uint32_t i = 0; i < n; i++) { obj *o = f + i < 14 ? C.s[S].cb[f + i] : 0; if (b) { b[i] = o; if (o) c_addref(o); } if (fc) fc[i] = o ? C.s[S].cbo[f + i] : 0; if (nc) nc[i] = o ? 4096 : 0; } } \
 X(P##GetShaderResources, void, uint32_t f, uint32_t n, obj **b) { for (uint32_t i = 0; i < n; i++) { b[i] = f + i < 128 ? C.s[S].srv[f + i] : 0; if (b[i]) c_addref(b[i]); } } \
 X(P##GetSamplers, void, uint32_t f, uint32_t n, obj **b) { for (uint32_t i = 0; i < n; i++) { b[i] = f + i < 16 ? C.s[S].samp[f + i] : 0; if (b[i]) c_addref(b[i]); } } \
 X(P##SetShaderResources, void, uint32_t f, uint32_t n, obj *const *b) { for (uint32_t i = 0; i < n && f + i < 128; i++) C.s[S].srv[f + i] = b ? b[i] : 0; } \
 X(P##SetSamplers, void, uint32_t f, uint32_t n, obj *const *b) { for (uint32_t i = 0; i < n && f + i < 16; i++) C.s[S].samp[f + i] = b ? b[i] : 0; } \
 X(P##GetShader, void, obj **s, void *ci, uint32_t *n) { *s = C.s[S].sh; if (*s) c_addref(*s); if (n) *n = 0; }
STAGE(VS, VS) STAGE(PS, PS) STAGE(CS, CS) STAGE(GS, GS) STAGE(HS, HS) STAGE(DS, DS)
#define g_gs C.s[GS].sh
#define g_hs C.s[HS].sh
#define g_ds C.s[DS].sh
#define IGN(n) W64ADDR(ID3D11DeviceContext, n, c_zero)
IGN(SOSetTargets) IGN(SetResourceMinLOD)
X(IASetInputLayout, void, obj *l) { C.il = l; }
X(IASetVertexBuffers, void, uint32_t f, uint32_t n, obj *const *b, const uint32_t *s, const uint32_t *o) { for (uint32_t i = 0; i < n && f + i < 16; i++) { C.vb[f + i] = b ? b[i] : 0; C.vbs[f + i] = s ? s[i] : 0; C.vbo[f + i] = o ? o[i] : 0; } }
X(IASetIndexBuffer, void, obj *b, uint32_t f, uint32_t o) { C.ib = b; C.ibf = f; C.ibo = o; }
X(IASetPrimitiveTopology, void, uint32_t t) { C.topo = t; }
/* getters hand back what was set, each with a reference the caller releases (COM rule) */
#define REF(o) ((o) ? (c_addref(o), (o)) : 0)
X(IAGetPrimitiveTopology, void, uint32_t *t) { *t = C.topo; }
X(IAGetInputLayout, void, obj **l) { *l = REF(C.il); }
X(IAGetVertexBuffers, void, uint32_t f, uint32_t n, obj **b, uint32_t *s, uint32_t *o) { for (uint32_t i = 0; i < n; i++) { int k = f + i < 16; if (b) b[i] = k ? REF(C.vb[f + i]) : 0; if (s) s[i] = k ? C.vbs[f + i] : 0; if (o) o[i] = k ? C.vbo[f + i] : 0; } }
X(IAGetIndexBuffer, void, obj **b, uint32_t *f, uint32_t *o) { if (b) *b = REF(C.ib); if (f) *f = C.ibf; if (o) *o = C.ibo; }
X(RSGetState, void, obj **s) { *s = REF(C.rs); }
X(RSGetScissorRects, void, uint32_t *n, int32_t *v) { if (v) { uint32_t k = *n < C.nsc ? *n : C.nsc; memcpy(v, C.sc, k * 16); if (*n > k) memset(v + 4 * k, 0, (*n - k) * 16); } else *n = C.nsc; }
X(OMGetBlendState, void, obj **b, float *f, uint32_t *m) { if (b) *b = REF(C.blend); if (f) memcpy(f, C.bf, 16); if (m) *m = C.smask; }
X(OMGetDepthStencilState, void, obj **d, uint32_t *r) { if (d) *d = REF(C.ds); if (r) *r = C.sref; }
X(OMGetRenderTargetsAndUnorderedAccessViews, void, uint32_t n, obj **r, obj **d, uint32_t us, uint32_t un, obj **u) { for (uint32_t i = 0; r && i < n; i++) r[i] = i < 8 ? REF(C.rtv[i]) : 0; if (d) *d = REF(C.dsv); for (uint32_t i = 0; u && i < un; i++) u[i] = us + i < 8 ? REF(C.ouav[us + i]) : 0; }
X(CSGetUnorderedAccessViews, void, uint32_t f, uint32_t n, obj **u) { for (uint32_t i = 0; i < n; i++) u[i] = f + i < 8 ? REF(C.uav[f + i]) : 0; }
X(RSSetState, void, obj *s) { C.rs = s; }
X(RSSetViewports, void, uint32_t n, const float *v) { C.nvp = n > 16 ? 16 : n; if (v) memcpy(C.vp, v, C.nvp * 24); }
X(RSSetScissorRects, void, uint32_t n, const int32_t *v) { C.nsc = n > 16 ? 16 : n; if (v) memcpy(C.sc, v, C.nsc * 16); }
X(RSGetViewports, void, uint32_t *n, float *v) { uint32_t k = C.nvp; if (v) memcpy(v, C.vp, (k < *n ? k : *n) * 24); *n = k; }
X(OMSetRenderTargets, void, uint32_t n, obj *const *r, obj *d) { end_enc(); for (int i = 0; i < 8; i++) C.rtv[i] = r && i < (int)n ? r[i] : 0; C.dsv = d; memset(C.ouav, 0, sizeof C.ouav); }
X(OMGetRenderTargets, void, uint32_t n, obj **r, obj **d) { for (uint32_t i = 0; r && i < n; i++) { r[i] = i < 8 ? C.rtv[i] : 0; if (r[i]) c_addref(r[i]); } if (d) { *d = C.dsv; if (*d) c_addref(*d); } }
X(OMSetBlendState, void, obj *b, const float *f, uint32_t m) { C.blend = b; for (int i = 0; i < 4; i++) C.bf[i] = f ? f[i] : 1; C.smask = m; }
X(OMSetDepthStencilState, void, obj *d, uint32_t r) { C.ds = d; C.sref = r; }
X(OMSetRenderTargetsAndUnorderedAccessViews, void, uint32_t n, obj *const *r, obj *d, uint32_t us, uint32_t un, obj *const *u, const uint32_t *cnt) { if (n != ~0u) { end_enc(); for (int i = 0; i < 8; i++) C.rtv[i] = r && i < (int)n ? r[i] : 0; C.dsv = d; } if (un != ~0u) { for (int i = 0; i < 8; i++) C.ouav[i] = 0; for (uint32_t i = 0; i < un && us + i < 8; i++) C.ouav[us + i] = u ? u[i] : 0; } }
X(CSSetUnorderedAccessViews, void, uint32_t f, uint32_t n, obj *const *u, const uint32_t *c) { for (uint32_t i = 0; i < n && f + i < 8; i++) C.uav[f + i] = u ? u[i] : 0; }
X(Flush, void, int x) { flush(0); }
M(ID3D11DeviceContext, ClearState, void, obj *t) { end_enc(); memset(&C, 0, sizeof C); C.smask = ~0u; g_gs = g_hs = g_ds = 0; }
M(ID3D11DeviceContext, GetType, uint32_t, obj *t) { return 0; }
M(ID3D11DeviceContext, GetContextFlags, uint32_t, obj *t) { return 0; }
static void attach(MTLRenderPassAttachmentDescriptor *a, obj *v) { a.texture = v->tex; a.level = v->vmip; if (v->res->dim == 3) a.depthPlane = v->vslice; else a.slice = v->vslice; a.loadAction = MTLLoadActionLoad; a.storeAction = MTLStoreActionStore; }
static int has_stencil(obj *v) { return v->res->tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8; }
X(ClearRenderTargetView, void, obj *v, const float *c) { end_enc(); for (uint32_t k = 0; k < (v->vcount ? v->vcount : 1); k++) { MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor]; attach(p.colorAttachments[0], v); if (k) { if (v->res->dim == 3) p.colorAttachments[0].depthPlane = v->vslice + k; else p.colorAttachments[0].slice = v->vslice + k; } p.colorAttachments[0].loadAction = MTLLoadActionClear; p.colorAttachments[0].clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]); [[cb() renderCommandEncoderWithDescriptor:p] endEncoding]; } }
X(ClearDepthStencilView, void, obj *v, uint32_t f, float d, uint8_t s) { end_enc(); for (uint32_t k = 0; k < (v->vcount ? v->vcount : 1); k++) { MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor]; attach(p.depthAttachment, v); p.depthAttachment.slice = v->vslice + k; if (f & 1) { p.depthAttachment.loadAction = MTLLoadActionClear; p.depthAttachment.clearDepth = d; } if (has_stencil(v)) { attach(p.stencilAttachment, v); p.stencilAttachment.slice = v->vslice + k; if (f & 2) { p.stencilAttachment.loadAction = MTLLoadActionClear; p.stencilAttachment.clearStencil = s; } } [[cb() renderCommandEncoderWithDescriptor:p] endEncoding]; } }
static void qmark(void) { if (C.q && g_re) { if (C.q->nq < 16) { uint32_t o = (g_visn++ % 8192) * 8; C.q->qoff[C.q->nq++] = o; [g_re setVisibilityResultMode:MTLVisibilityResultModeCounting offset:o]; } } }
static id<MTLRenderCommandEncoder> renc(void) {
    if (g_re) return g_re; MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor]; int any = 0;
    for (int i = 0; i < 8; i++) if (C.rtv[i]) { attach(p.colorAttachments[i], C.rtv[i]); any = 1; if (C.rtv[i]->vcount > 1) p.renderTargetArrayLength = C.rtv[i]->vcount; }
    if (C.dsv) { attach(p.depthAttachment, C.dsv); if (has_stencil(C.dsv)) attach(p.stencilAttachment, C.dsv); any = 1; if (C.dsv->vcount > 1) p.renderTargetArrayLength = C.dsv->vcount; }
    if (!any) return nil; p.visibilityResultBuffer = g_vis; g_re = [[cb() renderCommandEncoderWithDescriptor:p] retain]; qmark(); return g_re; }
static MTLBlendFactor bfac(uint32_t b, int al) { switch (b) { case 1: return 0; case 2: return MTLBlendFactorOne; case 3: return MTLBlendFactorSourceColor; case 4: return MTLBlendFactorOneMinusSourceColor; case 5: return MTLBlendFactorSourceAlpha; case 6: return MTLBlendFactorOneMinusSourceAlpha; case 7: return MTLBlendFactorDestinationAlpha; case 8: return MTLBlendFactorOneMinusDestinationAlpha; case 9: return MTLBlendFactorDestinationColor; case 10: return MTLBlendFactorOneMinusDestinationColor; case 11: return MTLBlendFactorSourceAlphaSaturated; case 14: return al ? MTLBlendFactorBlendAlpha : MTLBlendFactorBlendColor; case 15: return al ? MTLBlendFactorOneMinusBlendAlpha : MTLBlendFactorOneMinusBlendColor; case 16: return MTLBlendFactorSource1Color; case 17: return MTLBlendFactorOneMinusSource1Color; case 18: return MTLBlendFactorSource1Alpha; case 19: return MTLBlendFactorOneMinusSource1Alpha; } return MTLBlendFactorOne; }
static id<MTLRenderPipelineState> pso(void) {
    struct { obj *vs, *ps, *il; uint32_t st[16], f[9], smp, tc; uint32_t bl[66]; } k; memset(&k, 0, sizeof k); k.vs = C.s[VS].sh; k.ps = C.s[PS].sh; k.il = C.il; for (int i = 0; i < 16; i++) k.st[i] = C.vb[i] ? C.vbs[i] : 0;
    k.smp = 1; for (int i = 0; i < 8; i++) if (C.rtv[i]) { k.f[i] = (uint32_t)C.rtv[i]->tex.pixelFormat; k.smp = (uint32_t)C.rtv[i]->tex.sampleCount; } if (C.dsv) { k.f[8] = (uint32_t)C.dsv->tex.pixelFormat; k.smp = (uint32_t)C.dsv->tex.sampleCount; } if (C.blend) memcpy(k.bl, C.blend->st, 264); k.tc = C.topo == 1 ? 1 : C.topo <= 3 ? 2 : 3;
    NSData *kd = [NSData dataWithBytes:&k length:sizeof k]; id p = g_pso[kd]; if (p) return p == [NSNull null] ? nil : p;
    MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor new] autorelease]; d.vertexFunction = k.vs->fn; d.fragmentFunction = k.ps ? k.ps->fn : nil; d.rasterSampleCount = k.smp; d.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)k.tc;
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor]; uint32_t ub = 0; NSArray *at = k.vs->bi[@"attr"];
    for (NSArray *a in at) { int ok = 0; for (int i = 0; k.il && i < k.il->nel; i++) if (!strcasecmp(k.il->el[i].sem, [a[0] UTF8String]) && k.il->el[i].idx == [a[1] unsignedIntValue]) { uint32_t s = k.il->el[i].slot, r = [a[2] unsignedIntValue]; v.attributes[r].format = vf(k.il->el[i].fmt); v.attributes[r].offset = k.il->el[i].off; v.attributes[r].bufferIndex = 30 - s; ok = 1;
            if (!(ub >> s & 1)) { ub |= 1u << s; MTLVertexBufferLayoutDescriptor *l = v.layouts[30 - s]; uint32_t st = k.st[s]; l.stride = st ? st : 256; l.stepFunction = !st ? MTLVertexStepFunctionConstant : k.il->el[i].cls ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex; l.stepRate = !st ? 0 : k.il->el[i].cls ? k.il->el[i].step : 1; if (st && k.il->el[i].cls && !k.il->el[i].step) { l.stepFunction = MTLVertexStepFunctionConstant; l.stepRate = 0; } } break; }
        if (!ok) fprintf(stderr, "d3d11: %s reads %s%d, not in the input layout\n", k.vs->name, [a[0] UTF8String], [a[1] intValue]); }
    if (ub) d.vertexDescriptor = v;
    for (int i = 0; i < 8; i++) if (k.f[i]) { MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i]; c.pixelFormat = (MTLPixelFormat)k.f[i]; if (C.blend) { const uint32_t *b = k.bl + 2 + 8 * (k.bl[1] ? i : 0); uint32_t m = b[7] & 15; c.writeMask = (m & 1 ? MTLColorWriteMaskRed : 0) | (m & 2 ? MTLColorWriteMaskGreen : 0) | (m & 4 ? MTLColorWriteMaskBlue : 0) | (m & 8 ? MTLColorWriteMaskAlpha : 0); if (b[0]) { c.blendingEnabled = YES; c.sourceRGBBlendFactor = bfac(b[1], 0); c.destinationRGBBlendFactor = bfac(b[2], 0); c.rgbBlendOperation = (MTLBlendOperation)(b[3] - 1); c.sourceAlphaBlendFactor = bfac(b[4], 1); c.destinationAlphaBlendFactor = bfac(b[5], 1); c.alphaBlendOperation = (MTLBlendOperation)(b[6] - 1); } } }
    if (C.blend) d.alphaToCoverageEnabled = k.bl[0] != 0; if (k.f[8]) { d.depthAttachmentPixelFormat = (MTLPixelFormat)k.f[8]; if (k.f[8] == MTLPixelFormatDepth32Float_Stencil8) d.stencilAttachmentPixelFormat = (MTLPixelFormat)k.f[8]; }
    NSError *e = nil; p = [g_dev newRenderPipelineStateWithDescriptor:d error:&e]; if (!p) { fprintf(stderr, "d3d11: pipeline %s + %s: %s\n", k.vs->name, k.ps ? k.ps->name : "-", e.localizedDescription.UTF8String);
        static int nlog; if (nlog++ < 12) { MTLVertexDescriptor *vd = d.vertexDescriptor; for (int i = 0; i < 31; i++) { MTLVertexAttributeDescriptor *a = vd.attributes[i]; if (a.format == MTLVertexFormatInvalid) continue;
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[a.bufferIndex]; fprintf(stderr, "d3d11:   attr %d fmt %lu off %lu buf %lu stride %lu step %lu/%lu\n", i, (unsigned long)a.format, (unsigned long)a.offset, (unsigned long)a.bufferIndex, (unsigned long)l.stride, (unsigned long)l.stepFunction, (unsigned long)l.stepRate); }
            for (int i = 0; i < 8; i++) { MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i]; if (c.pixelFormat) fprintf(stderr, "d3d11:   color %d fmt %lu blend %d\n", i, (unsigned long)c.pixelFormat, (int)c.blendingEnabled); }
            fprintf(stderr, "d3d11:   depth %lu stencil %lu samples %lu\n", (unsigned long)d.depthAttachmentPixelFormat, (unsigned long)d.stencilAttachmentPixelFormat, (unsigned long)d.rasterSampleCount); } } g_pso[kd] = p ? p : [NSNull null]; [p release]; return p; }
static void bindstage(int s, id enc) {
    stage *g = &C.s[s]; if (!g->sh) return; NSDictionary *b = g->sh->bi; uint32_t lens[31] = {0};
#define SB(bf, of, ix) do { if (s == VS) [enc setVertexBuffer:bf offset:of atIndex:ix]; else if (s == PS) [enc setFragmentBuffer:bf offset:of atIndex:ix]; else [enc setBuffer:bf offset:of atIndex:ix]; } while (0)
#define STX(t, ix) do { if (s == VS) [enc setVertexTexture:t atIndex:ix]; else if (s == PS) [enc setFragmentTexture:t atIndex:ix]; else [enc setTexture:t atIndex:ix]; } while (0)
    for (NSArray *a in b[@"cb"]) { obj *o = g->cb[[a[0] intValue]]; static id<MTLBuffer> zero; if (!zero) zero = [g_dev newBufferWithLength:65536 options:MTLResourceStorageModeShared]; SB(o ? o->buf : zero, o ? (NSUInteger)g->cbo[[a[0] intValue]] * 16 : 0, [a[1] intValue]); }   /* SetConstantBuffers1 offsets count 16-byte constants */
    for (NSArray *a in b[@"srv"]) { obj *o = g->srv[[a[0] intValue]]; int ix = [a[1] intValue]; if ([a[2] isEqual:@"tex"]) STX(o ? o->tex : nil, ix); else if (o) { uint32_t st = [a[3] intValue]; SB(o->res->buf, (NSUInteger)o->first * (st ? st : 4), ix); lens[ix] = o->num * (st ? st : 4); } }
    for (NSArray *a in b[@"uav"]) { obj *o = (s == CS ? C.uav : C.ouav)[[a[0] intValue]]; int ix = [a[1] intValue]; if ([a[2] isEqual:@"tex"]) STX(o ? o->tex : nil, ix); else if (o) { uint32_t st = [a[3] intValue]; SB(o->res->buf, (NSUInteger)o->first * (st ? st : 4), ix); lens[ix] = o->num * (st ? st : 4); } }
    for (NSArray *a in b[@"samp"]) { obj *o = g->samp[[a[0] intValue]]; id<MTLSamplerState> ss = o ? o->ss : g_defsamp; int ix = [a[1] intValue]; if (s == VS) [enc setVertexSamplerState:ss atIndex:ix]; else if (s == PS) [enc setFragmentSamplerState:ss atIndex:ix]; else [enc setSamplerState:ss atIndex:ix]; }
    int li = [b[@"lens"] intValue]; if (li >= 0) { if (s == VS) [enc setVertexBytes:lens length:sizeof lens atIndex:li]; else if (s == PS) [enc setFragmentBytes:lens length:sizeof lens atIndex:li]; else [enc setBytes:lens length:sizeof lens atIndex:li]; } }
/* a geometry shader that only passes vertices on and picks the slice is built into a second form of each vertex shader it fits */
static obj *slice_vs(obj *vs, obj *gs) { for (int i = 0; i < 8; i++) if (vs->vgs[i] == gs) return vs->var[i]; NSString *s = [NSString stringWithFormat:@"%s__%s", vs->name, gs->name]; obj *o = 0; id<MTLFunction> mf = nil; id mb = nil; if (!g_bind[s] && vs->code && gs->code) made_shader(s.UTF8String, vs->code, vs->ncode, gs->code, gs->ncode, gs->name, &mf, &mb);
    if (g_bind[s] || mb) { o = mk(K_SH, "ID3D11VertexShader", "ID3D11DeviceChild"); snprintf(o->name, 64, "%s", s.UTF8String); o->fn = mf ?: [g_lib newFunctionWithName:s]; o->bi = mb ?: [g_bind[s] retain]; } else fprintf(stderr, "d3d11: no form of %s for %s\n", vs->name, gs->name); for (int i = 0; i < 8; i++) if (!vs->vgs[i]) { vs->vgs[i] = gs; vs->var[i] = o; break; } return o; }
static int predraw_(void); static int d11state(id<MTLRenderCommandEncoder> e); static int d11vb(id<MTLRenderCommandEncoder> e);
static void d11x(int indexed, uint32_t n, uint32_t ni, uint32_t first, int32_t base, uint32_t si);
/* tessellation, or a geometry shader that is more than a pass-through, runs through the Direct3D 12 path (d3d12.h d11x) */
static int x11(void) { return g_hs || g_ds || (g_gs && !g_gs->bi); }
static int predraw(void) { if (!g_gs || !g_gs->bi || g_hs || !C.s[VS].sh) return predraw_(); obj *vs = C.s[VS].sh, *gs = g_gs, *v = slice_vs(vs, gs); if (!v) return 0; C.s[VS].sh = v; g_gs = 0; int r = predraw_(); g_gs = gs; C.s[VS].sh = vs; return r; }
static int predraw_(void) {
    if (g_gs || g_hs || g_ds) { static int n; if (n++ < 5) fprintf(stderr, "d3d11: draw with a geometry or tessellation shader skipped\n"); return 0; }
    if (!C.s[VS].sh || !C.s[VS].sh->fn || (C.s[PS].sh && !C.s[PS].sh->fn) || C.topo < 1 || C.topo > 5) return 0;
    id<MTLRenderPipelineState> p = pso(); if (!p) return 0; id<MTLRenderCommandEncoder> e = renc(); if (!e) return 0; [e setRenderPipelineState:p]; return d11state(e) && d11vb(e); }
static int d11state(id<MTLRenderCommandEncoder> e) {
    uint32_t tw = ~0u, th = ~0u; for (int i = 0; i < 8; i++) if (C.rtv[i]) { tw = mipd(C.rtv[i]->res->w, C.rtv[i]->vmip); th = mipd(C.rtv[i]->res->h, C.rtv[i]->vmip); break; } if (tw == ~0u && C.dsv) { tw = mipd(C.dsv->res->w, C.dsv->vmip); th = mipd(C.dsv->res->h, C.dsv->vmip); }
    MTLViewport v[16]; for (uint32_t i = 0; i < C.nvp; i++) v[i] = (MTLViewport){C.vp[i][0], C.vp[i][1], C.vp[i][2], C.vp[i][3], C.vp[i][4], C.vp[i][5]}; if (C.nvp) [e setViewports:v count:C.nvp];
    const uint32_t *r = C.rs ? C.rs->st : (const uint32_t[]){3, 3, 0, 0, 0, 0, 1, 0, 0, 0}; [e setTriangleFillMode:r[0] == 2 ? MTLTriangleFillModeLines : MTLTriangleFillModeFill]; [e setCullMode:r[1] == 2 ? MTLCullModeFront : r[1] == 3 ? MTLCullModeBack : MTLCullModeNone]; [e setFrontFacingWinding:r[2] ? MTLWindingCounterClockwise : MTLWindingClockwise]; float cl, sl; memcpy(&cl, r + 4, 4); memcpy(&sl, r + 5, 4); [e setDepthBias:(float)(int32_t)r[3] slopeScale:sl clamp:cl]; [e setDepthClipMode:r[6] ? MTLDepthClipModeClip : MTLDepthClipModeClamp];
    MTLScissorRect sc = {0, 0, tw, th}; if (r[7] && C.nsc) { int32_t *q = C.sc[0]; int32_t x0 = q[0] < 0 ? 0 : q[0], y0 = q[1] < 0 ? 0 : q[1], x1 = q[2] > (int32_t)tw ? (int32_t)tw : q[2], y1 = q[3] > (int32_t)th ? (int32_t)th : q[3]; if (x1 <= x0 || y1 <= y0) return 0; sc = (MTLScissorRect){x0, y0, x1 - x0, y1 - y0}; } [e setScissorRect:sc];
    static id<MTLDepthStencilState> dd, none; if (!dd) { dd = mkds((const uint32_t[]){1, 1, 2, 0, 0xffff, 1, 1, 1, 8, 1, 1, 1, 8}); none = mkds((const uint32_t[]){0, 0, 8, 0, 0xffff, 1, 1, 1, 8, 1, 1, 1, 8}); } [e setDepthStencilState:!C.dsv ? none : C.ds ? C.ds->dss : dd]; [e setStencilReferenceValue:C.sref]; [e setBlendColorRed:C.bf[0] green:C.bf[1] blue:C.bf[2] alpha:C.bf[3]];
    return 1; }
static int d11vb(id<MTLRenderCommandEncoder> e) { for (int i = 0; i < 16; i++) if (C.vb[i]) [e setVertexBuffer:C.vb[i]->buf offset:C.vbo[i] atIndex:30 - i]; bindstage(VS, e); bindstage(PS, e); return 1; }
static MTLPrimitiveType prim(void) { static const MTLPrimitiveType t[] = {0, MTLPrimitiveTypePoint, MTLPrimitiveTypeLine, MTLPrimitiveTypeLineStrip, MTLPrimitiveTypeTriangle, MTLPrimitiveTypeTriangleStrip}; return t[C.topo]; }
static void drw(uint32_t n, uint32_t inst, uint32_t first, uint32_t fi_) { if (n && inst && x11()) { d11x(0, n, inst, first, 0, fi_); return; } if (n && inst && predraw()) [g_re drawPrimitives:prim() vertexStart:first vertexCount:n instanceCount:inst baseInstance:fi_]; }
static void dri(uint32_t n, uint32_t inst, uint32_t first, int32_t bv, uint32_t fi_) { if (n && inst && x11()) { d11x(1, n, inst, first, bv, fi_); return; } if (n && inst && C.ib && predraw()) { int s = C.ibf == 57; [g_re drawIndexedPrimitives:prim() indexCount:n indexType:s ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32 indexBuffer:C.ib->buf indexBufferOffset:C.ibo + first * (s ? 2 : 4) instanceCount:inst baseVertex:bv baseInstance:fi_]; } }
X(Draw, void, uint32_t n, uint32_t f) { drw(n, 1, f, 0); }
X(DrawIndexed, void, uint32_t n, uint32_t f, int32_t b) { dri(n, 1, f, b, 0); }
X(DrawInstanced, void, uint32_t n, uint32_t i, uint32_t f, uint32_t fi_) { drw(n, i, f, fi_); }
X(DrawIndexedInstanced, void, uint32_t n, uint32_t i, uint32_t f, int32_t b, uint32_t fi_) { dri(n, i, f, b, fi_); }
X(DrawInstancedIndirect, void, obj *b, uint32_t o) { if (predraw()) [g_re drawPrimitives:prim() indirectBuffer:b->buf indirectBufferOffset:o]; }
X(DrawIndexedInstancedIndirect, void, obj *b, uint32_t o) { if (C.ib && predraw()) [g_re drawIndexedPrimitives:prim() indexType:C.ibf == 57 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32 indexBuffer:C.ib->buf indexBufferOffset:C.ibo indirectBuffer:b->buf indirectBufferOffset:o]; }
static void disp(uint32_t x, uint32_t y, uint32_t z, obj *ib, uint32_t io) { obj *s = C.s[CS].sh; if (!s || !s->cps) return; end_enc(); id<MTLComputeCommandEncoder> e = [cb() computeCommandEncoder]; [e setComputePipelineState:s->cps]; bindstage(CS, e); int i = 0; for (NSNumber *n in s->bi[@"tgsm"]) [e setThreadgroupMemoryLength:([n unsignedIntValue] + 15) & ~15u atIndex:i++]; NSArray *t = s->bi[@"threads"]; MTLSize tg = MTLSizeMake([t[0] intValue], [t[1] intValue], [t[2] intValue]); if (ib) [e dispatchThreadgroupsWithIndirectBuffer:ib->buf indirectBufferOffset:io threadsPerThreadgroup:tg]; else [e dispatchThreadgroups:MTLSizeMake(x, y, z) threadsPerThreadgroup:tg]; [e endEncoding]; }
X(Dispatch, void, uint32_t x, uint32_t y, uint32_t z) { if (x && y && z) disp(x, y, z, 0, 0); }
X(DispatchIndirect, void, obj *b, uint32_t o) { disp(0, 0, 0, b, o); }
/* reading a staging resource waits only for the work that wrote it */
static uint32_t readwait(obj *r, uint32_t type, uint32_t fl) { if (r->usage != 3 || type != 1) { flush(1); return 0; } id<MTLCommandBuffer> c = r->wcb; if (!c) return 0; if (c == g_cb) flush(0); if (c.status < MTLCommandBufferStatusCompleted) { if (fl & 0x100000) return 0x887a000au; [c waitUntilCompleted]; } [r->wcb release]; r->wcb = nil; return 0; }
X(Map, uint32_t, obj *r, uint32_t sub, uint32_t type, uint32_t fl, uint64_t *m) {
    if (r->kind == K_BUF) { if (type == 4) { id<MTLBuffer> n = [g_dev newBufferWithLength:r->buf.length options:MTLResourceStorageModeShared]; [r->buf release]; r->buf = n; } else if (type != 5) { uint32_t w = readwait(r, type, fl); if (w) return w; } m[0] = (uint64_t)r->buf.contents; m[1] = (uint64_t)r->size << 32 | r->size; return 0; }
    if (!r->stg) return E_INVALIDARG; if (type == 4) { id<MTLBuffer> n = [g_dev newBufferWithLength:r->stg.length options:MTLResourceStorageModeShared]; [r->stg release]; r->stg = n; } else if (type != 5) { uint32_t w = readwait(r, type, fl); if (w) return w; }
    uint32_t row, rows; pitch(r, sub % r->mips, &row, &rows); m[0] = (uint64_t)r->stg.contents + r->stgoff[sub]; m[1] = (uint64_t)(r->stgpitch[sub % r->mips] * rows) << 32 | r->stgpitch[sub % r->mips]; return 0; }
X(Unmap, void, obj *r, uint32_t sub) { if (r->kind == K_TEX && r->usage == 2) { uint32_t m = sub % r->mips, row, rows; pitch(r, m, &row, &rows); upload(r, sub, (uint8_t *)r->stg.contents + r->stgoff[sub], r->stgpitch[m], r->stgpitch[m] * rows, 0); } }
X(UpdateSubresource, void, obj *r, uint32_t sub, const uint32_t *box, const void *p, uint32_t rp, uint32_t dp) {
    if (r->kind == K_BUF) { uint32_t o = box ? box[0] : 0, n = box ? box[3] - box[0] : r->size; id<MTLBuffer> s = [g_dev newBufferWithBytes:p length:n options:MTLResourceStorageModeShared]; if (!o && n == r->size) { id<MTLBuffer> f = [g_dev newBufferWithLength:r->buf.length options:MTLResourceStorageModeShared]; memcpy(f.contents, p, n); if (r->bind & ~4u) { id<MTLBlitCommandEncoder> e = blit(); [e copyFromBuffer:s sourceOffset:0 toBuffer:r->buf destinationOffset:0 size:n]; [e endEncoding]; [f release]; } else { [r->buf release]; r->buf = f; } } else { id<MTLBlitCommandEncoder> e = blit(); [e copyFromBuffer:s sourceOffset:0 toBuffer:r->buf destinationOffset:o size:n]; [e endEncoding]; } [s release]; return; }
    if (r->tex) upload(r, sub, p, rp, dp, box); }
static void copysub(obj *d, uint32_t ds, uint32_t x, uint32_t y, uint32_t z, obj *s, uint32_t ss, const uint32_t *box) {
    id<MTLBlitCommandEncoder> e = blit();
    if (d->kind == K_BUF) { uint32_t o = box ? box[0] : 0, n = box ? box[3] - box[0] : s->size; [e copyFromBuffer:s->buf sourceOffset:o toBuffer:d->buf destinationOffset:x size:n]; [e endEncoding]; return; }
    uint32_t sm = ss % s->mips, dm = ds % d->mips; fmtinfo f = fi(s->fmt, s->bind & 0x40); MTLSize sz = box ? MTLSizeMake(box[3] - box[0], box[4] - box[1], box[5] - box[2]) : MTLSizeMake(mipd(s->w, sm), mipd(s->h, sm), s->dim == 3 ? mipd(s->d, sm) : 1); MTLOrigin so = box ? MTLOriginMake(box[0], box[1], box[2]) : MTLOriginMake(0, 0, 0), dd = MTLOriginMake(x, y, z); uint32_t rows = (uint32_t)(sz.height + f.blk - 1) / f.blk;
    if (s->tex && d->tex) [e copyFromTexture:s->tex sourceSlice:ss / s->mips sourceLevel:sm sourceOrigin:so sourceSize:sz toTexture:d->tex destinationSlice:ds / d->mips destinationLevel:dm destinationOrigin:dd];
    else if (s->tex) [e copyFromTexture:s->tex sourceSlice:ss / s->mips sourceLevel:sm sourceOrigin:so sourceSize:sz toBuffer:d->stg destinationOffset:d->stgoff[ds] + y / f.blk * d->stgpitch[dm] + x / f.blk * f.bpp destinationBytesPerRow:d->stgpitch[dm] destinationBytesPerImage:(NSUInteger)d->stgpitch[dm] * rows options:s->bind & 0x40 && f.aspect == 3 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
    else if (d->tex) [e copyFromBuffer:s->stg sourceOffset:s->stgoff[ss] + so.y / f.blk * s->stgpitch[sm] + so.x / f.blk * f.bpp sourceBytesPerRow:s->stgpitch[sm] sourceBytesPerImage:(NSUInteger)s->stgpitch[sm] * rows sourceSize:sz toTexture:d->tex destinationSlice:ds / d->mips destinationLevel:dm destinationOrigin:dd];
    else for (uint32_t r = 0; r < rows; r++) [e copyFromBuffer:s->stg sourceOffset:s->stgoff[ss] + r * s->stgpitch[sm] toBuffer:d->stg destinationOffset:d->stgoff[ds] + r * d->stgpitch[dm] size:(sz.width + f.blk - 1) / f.blk * f.bpp];
    [e endEncoding]; }
static void wrote(obj *d) { if (d->usage != 3) return; id<MTLCommandBuffer> c = [cb() retain]; [d->wcb release]; d->wcb = c; }
X(UpdateSubresource1, void, obj *r, uint32_t sub, const uint32_t *box, const void *p, uint32_t rp, uint32_t dp, uint32_t fl) { w_ID3D11DeviceContext_UpdateSubresource(self, r, sub, box, p, rp, dp); }   /* NO_OVERWRITE / DISCARD only allow skipping work */
X(CopySubresourceRegion, void, obj *d, uint32_t ds, uint32_t x, uint32_t y, uint32_t z, obj *s, uint32_t ss, const uint32_t *box) { copysub(d, ds, x, y, z, s, ss, box); wrote(d); }
X(CopySubresourceRegion1, void, obj *d, uint32_t ds, uint32_t x, uint32_t y, uint32_t z, obj *s, uint32_t ss, const uint32_t *box, uint32_t fl) { copysub(d, ds, x, y, z, s, ss, box); wrote(d); }   /* the copy flags only allow a driver to skip work */
X(CopyResource, void, obj *d, obj *s) { uint32_t n = d->kind == K_BUF ? 1 : d->mips * d->arr; for (uint32_t i = 0; i < n; i++) copysub(d, i, 0, 0, 0, s, i, 0); wrote(d); }
X(GenerateMips, void, obj *v) { if (v->tex && v->tex.mipmapLevelCount > 1) { id<MTLBlitCommandEncoder> e = blit(); [e generateMipmapsForTexture:v->tex]; [e endEncoding]; } }
X(ResolveSubresource, void, obj *d, uint32_t ds, obj *s, uint32_t ss, uint32_t f) { end_enc(); MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor]; p.colorAttachments[0].texture = s->tex; p.colorAttachments[0].slice = ss; p.colorAttachments[0].loadAction = MTLLoadActionLoad; p.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve; p.colorAttachments[0].resolveTexture = d->tex; p.colorAttachments[0].resolveLevel = ds % d->mips; p.colorAttachments[0].resolveSlice = ds / d->mips; [[cb() renderCommandEncoderWithDescriptor:p] endEncoding]; }
/* an image is cleared by a render pass that only clears; its texture must have been made drawable */
static void clear_image(obj *v, const double *c) { end_enc(); if (!(v->res->tex.usage & MTLTextureUsageRenderTarget)) { static int n; if (n++ < 3) fprintf(stderr, "d3d11: clear of a not drawable image, format %u\n", v->vfmt); return; } uint32_t nk = v->res->dim == 3 ? (uint32_t)(v->res->d >> v->vmip ? v->res->d >> v->vmip : 1) : v->vcount ? v->vcount : 1; for (uint32_t k = 0; k < nk; k++) { MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor]; attach(p.colorAttachments[0], v); if (v->res->dim == 3) p.colorAttachments[0].depthPlane = k; else if (k) p.colorAttachments[0].slice = v->vslice + k; p.colorAttachments[0].loadAction = MTLLoadActionClear; p.colorAttachments[0].clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]); [[cb() renderCommandEncoderWithDescriptor:p] endEncoding]; } }
X(ClearUnorderedAccessViewUint, void, obj *v, const uint32_t *c) { if (v->res->kind == K_BUF) { id<MTLBuffer> s = [g_dev newBufferWithLength:v->res->size options:MTLResourceStorageModeShared]; for (uint32_t i = 0; i < v->res->size / 4; i++) ((uint32_t *)s.contents)[i] = c[0]; id<MTLBlitCommandEncoder> e = blit(); [e copyFromBuffer:s sourceOffset:0 toBuffer:v->res->buf destinationOffset:0 size:v->res->size & ~3u]; [e endEncoding]; [s release]; } else { double k[4]; for (int i = 0; i < 4; i++) k[i] = c[i]; clear_image(v, k); } }
X(ClearUnorderedAccessViewFloat, void, obj *v, const float *c) { if (v->res->kind == K_BUF) w_ID3D11DeviceContext_ClearUnorderedAccessViewUint(self, v, (const uint32_t *)c); else { double k[4]; for (int i = 0; i < 4; i++) k[i] = c[i]; clear_image(v, k); } }
X(Begin, void, obj *q) { q->nq = 0; if (q->qtype == 1 || q->qtype == 5) { C.q = q; qmark(); } }
X(End, void, obj *q) { if (q->qtype == 1 || q->qtype == 5) { if (g_re) [g_re setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0]; C.q = 0; } [q->qcb release]; q->qcb = [cb() retain]; q->qval = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
X(GetData, uint32_t, obj *q, void *d, uint32_t n, uint32_t fl) { if (!q->qcb) return 0x887a0001u; if (q->qcb == g_cb && !(fl & 1)) flush(0); if (q->qcb.status < MTLCommandBufferStatusCompleted) return 1; if (!d || !n) return 0; uint64_t v = 0; if (q->qtype == 0) { *(uint32_t *)d = 1; return 0; } if (q->qtype == 1 || q->qtype == 5) { for (int i = 0; i < q->nq; i++) v += ((uint64_t *)g_vis.contents)[q->qoff[i] / 8]; if (q->qtype == 5) { *(uint32_t *)d = v != 0; return 0; } } if (q->qtype == 2) v = q->qval; memset(d, 0, n); if (q->qtype == 3) v = 1000000000; memcpy(d, &v, n < 8 ? n : 8); return 0; }
X(SetPredication, void, obj *p, int v) { if (p) { static int n; if (n++ < 3) fprintf(stderr, "d3d11: predication ignored\n"); } }
/* ---- devices, DXGI */
static int init(void) {
    if (g_dev) return 1; g_dev = MTLCreateSystemDefaultDevice(); if (!g_dev) return 0; g_q = [g_dev newCommandQueue]; g_pso = [NSMutableDictionary new]; g_vis = [g_dev newBufferWithLength:65536 options:MTLResourceStorageModeShared]; const char *dir = getenv("W64_SHADERS"); NSString *base = dir ? [NSString stringWithUTF8String:dir] : [[NSBundle mainBundle] resourcePath]; NSError *e = nil;
    g_lib = [g_dev newLibraryWithURL:[NSURL fileURLWithPath:[base stringByAppendingPathComponent:@"shaders.metallib"]] error:&e]; NSData *j = [NSData dataWithContentsOfFile:[base stringByAppendingPathComponent:@"shaders.json"]]; if (j) g_bind = [[NSJSONSerialization JSONObjectWithData:j options:0 error:nil] retain];
    MTLSamplerDescriptor *s = [[MTLSamplerDescriptor new] autorelease]; s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear; s.mipFilter = MTLSamplerMipFilterLinear; g_defsamp = [g_dev newSamplerStateWithDescriptor:s];
    fprintf(stderr, "d3d11: %s, %lu shaders\n", g_dev.name.UTF8String, g_lib ? (unsigned long)g_lib.functionNames.count : 0ul); g_device = mk(K_DEV, "ID3D11Device1", "ID3D11Device"); g_ctx = mk(K_CTX, "ID3D11DeviceContext1", "ID3D11DeviceChild ID3D11DeviceContext"); return 1; }
W64(d3d11, D3D11CreateDevice, uint32_t, void *ad, uint32_t ty, void *sw, uint32_t fl, const uint32_t *lv, uint32_t nl, uint32_t sdk, obj **dev, uint32_t *fl_out, obj **ctx) { @autoreleasepool { if (!init()) return 0x887a0004u; uint32_t L = 0xb000; if (lv && nl) { L = 0; for (uint32_t i = 0; i < nl && !L; i++) if (lv[i] <= 0xb000) L = lv[i]; if (!L) return E_INVALIDARG; } if (fl_out) *fl_out = L; if (dev) { *dev = g_device; c_addref(g_device); } if (ctx) { *ctx = g_ctx; c_addref(g_ctx); } return 0; } }
UNK(IDXGIFactory1) UNK(IDXGIAdapter1) UNK(IDXGIOutput) UNK(IDXGISwapChain) UNK(IDXGIDevice1)
static obj *g_fac, *g_ada, *g_outp;
static obj *fac(void) { if (!g_fac) { init(); g_fac = mk(K_FACTORY, "IDXGIFactory6", "IDXGIObject IDXGIFactory IDXGIFactory1 IDXGIFactory2 IDXGIFactory3 IDXGIFactory4 IDXGIFactory5"); g_ada = mk(K_ADAPTER, "IDXGIAdapter4", "IDXGIObject IDXGIAdapter IDXGIAdapter1 IDXGIAdapter2 IDXGIAdapter3"); g_outp = mk(K_ADAPTER, "IDXGIOutput6", "IDXGIObject IDXGIOutput IDXGIOutput1 IDXGIOutput2 IDXGIOutput3 IDXGIOutput4 IDXGIOutput5"); } c_addref(g_fac); return g_fac; }
W64(dxgi, CreateDXGIFactory, uint32_t, const void *iid, obj **o) { *o = fac(); return 0; }
W64(dxgi, CreateDXGIFactory1, uint32_t, const void *iid, obj **o) { *o = fac(); return 0; }
static WINAPI64 uint32_t f_enum(obj *t, uint32_t i, obj **o) { if (i) { *o = 0; return 0x887a0002u; } *o = g_ada; c_addref(g_ada); return 0; }
W64ADDR(IDXGIFactory1, EnumAdapters, f_enum) W64ADDR(IDXGIFactory1, EnumAdapters1, f_enum) W64ADDR(IDXGIFactory1, MakeWindowAssociation, c_zero)
static WINAPI64 uint32_t a_desc1(obj *t, uint8_t *d) { WINAPI64 uint32_t a_desc(obj *, uint8_t *); memset(d + 304, 0, 8); return a_desc(t, d); }
WINAPI64 uint32_t a_desc(obj *t, uint8_t *d) { memset(d, 0, 304); NSString *n = g_dev.name; for (NSUInteger i = 0; i < n.length && i < 127; i++) ((uint16_t *)d)[i] = [n characterAtIndex:i]; uint32_t v[2] = {0x10de, 0x2d05}; memcpy(d + 256, v, 8); uint64_t m = g_dev.recommendedMaxWorkingSetSize; memcpy(d + 272, &m, 8); return 0; }
W64ADDR(IDXGIAdapter1, GetDesc, a_desc) W64ADDR(IDXGIAdapter1, GetDesc1, a_desc1)
M(IDXGIAdapter1, EnumOutputs, uint32_t, obj *t, uint32_t i, obj **o) { if (i) { *o = 0; return 0x887a0002u; } *o = g_outp; c_addref(g_outp); return 0; }
static WINAPI64 uint32_t d_adapter(obj *t, obj **o) { obj *f = fac(); c_release(f); *o = g_ada; c_addref(g_ada); return 0; }
static WINAPI64 uint32_t d_parent(obj *t, const void *iid, obj **o) { *o = fac(); return 0; }
W64ADDR(IDXGIDevice1, GetAdapter, d_adapter) W64ADDR(IDXGIAdapter1, GetParent, d_parent) W64ADDR(IDXGIDevice1, SetMaximumFrameLatency, c_zero)
/* ---- swap chain: the back buffer is an ordinary texture, copied to the window's drawable by Present */
W64NativeView *w64_view(void *);
struct t12; static uint32_t present12(obj *s, uint32_t sync, uint32_t fl); static void sw12_make(obj *s, struct t12 *q, uint32_t n); static void swbufs(obj *s); static void sw12_count(obj *s, uint32_t n); static void *sw12_buf(obj *s, uint32_t i); static int is12(void *dev);
/* a 0 width or height means "the window's size". Take the size the program gave its window first: the Mac view may not
   be laid out yet and must not be read off the main thread. A 0 x 0 back buffer made SDL drop Direct3D 11 in 3 of 4
   ScummVM starts. Never 0: a later ResizeBuffers brings the real size. */
static void swsize(void *hwnd, uint32_t *w, uint32_t *h) {
    if (!*w || !*h) { void *w64_native_fn(const char *, const char *); WINAPI64 int (*gcr)(void *, int32_t *) = w64_native_fn("USER32.dll", "GetClientRect"); int32_t r[4] = {0};
        if (gcr && gcr(hwnd, r)) { if (!*w) *w = r[2] - r[0]; if (!*h) *h = r[3] - r[1]; } }
    if (!*w || !*h) { W64NativeView *v = w64_view(hwnd); __block CGSize z = {0, 0}; void (^g)(void) = ^{ z = v.bounds.size; }; if (pthread_main_np()) g(); else dispatch_sync(dispatch_get_main_queue(), g);
        if (!*w) *w = z.width; if (!*h) *h = z.height; }
    if (!*w) *w = 1; if (!*h) *h = 1; }
static obj *mkswap(const uint32_t *d) { /* DXGI_SWAP_CHAIN_DESC: w h refresh(2) fmt order scaling samples qual usage bufs pad hwnd(8) windowed effect flags */
    obj *s = mk(K_SWAP, "IDXGISwapChain1", "IDXGIObject IDXGIDeviceSubObject IDXGISwapChain"); memcpy(s->st, d, 72); void *h = *(void **)(d + 12); W64NativeView *v = w64_view(h); uint32_t aw = s->st[0], ah = s->st[1]; swsize(h, &s->st[0], &s->st[1]);
    fprintf(stderr, "d3d11: swap chain %ux%u (asked %ux%u), format %u, view %s\n", s->st[0], s->st[1], aw, ah, s->st[4], v ? "ok" : "MISSING");
    s->layer = [CAMetalLayer layer]; s->layer.device = g_dev; s->layer.pixelFormat = MTLPixelFormatBGRA8Unorm; s->layer.framebufferOnly = NO; s->layer.drawableSize = CGSizeMake(s->st[0], s->st[1]);
    CAMetalLayer *ly = [s->layer retain]; __block W64NativeWindow *wn = nil;
#if TARGET_OS_IOS
    void (^at)(void) = ^{ [CATransaction begin]; [CATransaction setDisableActions:YES];
        ly.frame = v.layer.bounds; ly.opaque = YES; ly.contentsScale = UIScreen.mainScreen.scale; [v.layer addSublayer:ly];
        [CATransaction commit]; [CATransaction flush]; wn = v.window;
        fprintf(stderr, "d3d11: ios swap chain layer on %s %.0fx%.0f\n", NSStringFromClass(v.class).UTF8String, v.bounds.size.width, v.bounds.size.height); };
#else
    s->layer.frame = v.bounds; s->layer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
    void (^at)(void) = ^{ [CATransaction begin]; [CATransaction setDisableActions:YES];
        /* the game's layer sits on top of the window's own layer, filling it: replacing the layer of a layer-backed view is
           undone by AppKit on some Macs, which left the window showing only its background */
        v.wantsLayer = YES; ly.frame = v.layer.bounds; ly.opaque = YES; [v.layer addSublayer:ly]; [CATransaction commit]; [CATransaction flush]; wn = v.window;
        fprintf(stderr, "d3d11: swap chain layer on %s %.0fx%.0f (view layer %s)\n", v.className.UTF8String, v.bounds.size.width, v.bounds.size.height, v.layer.className.UTF8String); };
#endif
    if (pthread_main_np()) at(); else dispatch_sync(dispatch_get_main_queue(), at); s->win = wn;
    uint32_t f = s->st[4] == 28 || s->st[4] == 29 ? s->st[4] : s->st[4]; mktex(2, s->st[0], s->st[1], 1, 1, 1, f, 1, 0, 0x28, 0, 0, 0, &s->back); return s; }
M(IDXGIFactory1, CreateSwapChain, uint32_t, obj *t, void *dev, const uint32_t *d, obj **o) { @autoreleasepool { init(); *o = mkswap(d); if (is12(dev)) sw12_make(*o, dev, d[10]); return 0; } }
W64(d3d11, D3D11CreateDeviceAndSwapChain, uint32_t, void *ad, uint32_t ty, void *sw, uint32_t fl, const uint32_t *lv, uint32_t nl, uint32_t sdk, const uint32_t *sd, obj **sc, obj **dev, uint32_t *flo, obj **ctx) { @autoreleasepool { uint32_t r = w_d3d11_D3D11CreateDevice(ad, ty, sw, fl, lv, nl, sdk, dev, flo, ctx); if (!r && sd && sc) *sc = mkswap(sd); return r; } }
M(IDXGISwapChain, GetBuffer, uint32_t, obj *s, uint32_t i, const void *iid, obj **o) { if (s->priv) { *o = sw12_buf(s, i); return *o ? 0 : E_INVALIDARG; } *o = s->back; c_addref(s->back); return 0; }
M(IDXGISwapChain, GetDesc, uint32_t, obj *s, uint32_t *d) { memcpy(d, s->st, 72); return 0; }
M(IDXGISwapChain, ResizeBuffers, uint32_t, obj *s, uint32_t n, uint32_t w, uint32_t h, uint32_t f, uint32_t fl) { end_enc(); swsize(*(void **)(s->st + 12), &w, &h); s->st[0] = w; s->st[1] = h; if (f) s->st[4] = f; if (s->priv) { s->layer.drawableSize = CGSizeMake(w, h); sw12_count(s, n); swbufs(s); return 0; } c_release(s->back); s->layer.drawableSize = CGSizeMake(w, h); return mktex(2, w, h, 1, 1, 1, s->st[4], 1, 0, 0x28, 0, 0, 0, &s->back); }
W64ADDR(IDXGISwapChain, ResizeTarget, c_zero) W64ADDR(IDXGISwapChain, SetFullscreenState, c_zero)
M(IDXGISwapChain, GetFullscreenState, uint32_t, obj *s, int *f, obj **t) { if (f) *f = 0; if (t) *t = 0; return 0; }
static id<MTLRenderPipelineState> g_blitp;
/* the back buffer drawn over the whole drawable: converts the pixel format and scales to the window's size */
int pe2_present_surface(CAMetalLayer *ly, id<MTLTexture> src, id<MTLCommandBuffer> cb, void (*draw)(id<MTLTexture>, id<MTLTexture>));
static id<MTLCommandBuffer> g_pcb;   /* Direct3D 12 presents into its own command buffer */
extern id<MTLFence> pe2_present_fence;
static void present_draw(id<MTLTexture> src, id<MTLTexture> dst) {
    static MTLPixelFormat pf; if (g_blitp && pf != dst.pixelFormat) { [g_blitp release]; g_blitp = nil; }
    if (!g_blitp) {
        NSString *code = @"#include <metal_stdlib>\nusing namespace metal;\nstruct V { float4 p [[position]]; float2 t; };\n"
            "vertex V pv(uint i [[vertex_id]]) { float2 q = float2((i << 1) & 2, i & 2); V o; o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1); o.t = q; return o; }\n"
            "fragment float4 pf(V i [[stage_in]], texture2d<float> t [[texture(0)]]) { constexpr sampler s(filter::linear, address::clamp_to_edge); return t.sample(s, i.t); }\n";
        NSError *e = nil; id<MTLLibrary> l = [g_dev newLibraryWithSource:code options:nil error:&e];
        if (!l) { static int said; if (!said++) fprintf(stderr, "d3d11: present shader did not compile: %s\n", e.localizedDescription.UTF8String); return; }
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new]; id<MTLFunction> v = [l newFunctionWithName:@"pv"], f = [l newFunctionWithName:@"pf"];
        d.vertexFunction = v; d.fragmentFunction = f; d.colorAttachments[0].pixelFormat = dst.pixelFormat;
        g_blitp = [g_dev newRenderPipelineStateWithDescriptor:d error:&e]; pf = dst.pixelFormat; [v release]; [f release]; [d release]; [l release];
        if (!g_blitp) { static int said; if (!said++) fprintf(stderr, "d3d11: present pipeline failed: %s\n", e.localizedDescription.UTF8String); return; }
    }
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor]; rp.colorAttachments[0].texture = dst; rp.colorAttachments[0].loadAction = MTLLoadActionDontCare; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> r = [(g_pcb ? g_pcb : cb()) renderCommandEncoderWithDescriptor:rp]; if (pe2_present_fence) [r waitForFence:pe2_present_fence beforeStages:MTLRenderStageFragment]; [r setRenderPipelineState:g_blitp]; [r setFragmentTexture:src atIndex:0]; [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r endEncoding];
}
M(IDXGISwapChain, Present, uint32_t, obj *s, uint32_t sync, uint32_t fl) { if (s->priv) return present12(s, sync, fl); @autoreleasepool { end_enc(); if (fl & 1) return 0;
#if !TARGET_OS_IOS
    s->layer.displaySyncEnabled = sync != 0;
#endif
    static uint64_t n, t0; id<CAMetalDrawable> dr = pe2_present_surface(s->layer, s->back->tex, cb(), present_draw) ? nil : [s->layer nextDrawable];   /* frames reach the window as IOSurfaces (d9glue.m) */ n++; if (n == 60) fprintf(stderr, "d3d11: 60 frames presented\n"); if (n % 600 == 1) { uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); if (n > 1) fprintf(stderr, "d3d11: %.1f fps (600 frames)\n", 600e9 / (t - t0)); t0 = t; }
    if (dr) { MTLPixelFormat p = s->back->tex.pixelFormat; id<MTLTexture> src = s->back->tex;
        /* a window layer takes BGRA, not RGBA (Apple's drivers refuse RGBA8 and keep the old format) */
        MTLPixelFormat lf = p == MTLPixelFormatRGBA8Unorm ? MTLPixelFormatBGRA8Unorm : p == MTLPixelFormatRGBA8Unorm_sRGB ? MTLPixelFormatBGRA8Unorm_sRGB : p;
        if (lf != s->layer.pixelFormat) s->layer.pixelFormat = lf;
        if (dr.texture.pixelFormat == src.pixelFormat && dr.texture.width == src.width && dr.texture.height == src.height) {
            id<MTLBlitCommandEncoder> e = [cb() blitCommandEncoder]; [e copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(src.width, src.height, 1) toTexture:dr.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; [e endEncoding];
        } else present_draw(src, dr.texture);   /* another format or size (Retina, a resized window): drawn, not copied; nothing was shown before */
        [cb() presentDrawable:dr]; }
    const char *sd = getenv("W64_SHOT"); static uint64_t at; if (!at) at = getenv("W64_SHOT_AT") ? strtoull(getenv("W64_SHOT_AT"), 0, 0) : 30; if (sd && n % at == 0) { id<MTLBuffer> b = [g_dev newBufferWithLength:s->st[0] * s->st[1] * 4 options:MTLResourceStorageModeShared]; id<MTLBlitCommandEncoder> e = [cb() blitCommandEncoder]; [e copyFromTexture:s->back->tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(s->st[0], s->st[1], 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:s->st[0] * 4 destinationBytesPerImage:s->st[0] * s->st[1] * 4]; [e endEncoding]; flush(1); FILE *f = fopen(sd, "wb"); if (f) { fwrite(b.contents, 1, b.length, f); fclose(f); } }
    flush(0); return 0; } }

/* 11.1 and DXGI 1.2 */
M(IDXGIFactory2, CreateSwapChainForHwnd, uint32_t, obj *t, void *dev, void *hwnd, const uint32_t *d, void *fs, void *out, obj **o) { @autoreleasepool { init(); uint32_t k[18] = {d[0], d[1], 0, 1, d[2], 0, 0, d[4] ? d[4] : 1, d[5], d[6], d[7]}; memcpy(k + 12, &hwnd, 8); k[14] = 1; k[15] = d[9]; k[16] = d[11]; *o = mkswap(k); if (is12(dev)) sw12_make(*o, dev, d[7]); return 0; } }
M(IDXGIFactory2, IsWindowedStereoEnabled, int, obj *t) { return 0; }
M(IDXGISwapChain1, GetDesc1, uint32_t, obj *s, uint32_t *d) { uint32_t v[12] = {s->st[0], s->st[1], s->st[4], 0, 1, 0, s->st[9], s->st[10], 0, s->st[15], 0, s->st[16]}; memcpy(d, v, 48); return 0; }
M(IDXGISwapChain1, Present1, uint32_t, obj *s, uint32_t sync, uint32_t fl, void *p) { return w_IDXGISwapChain_Present(s, sync, fl); }
M(IDXGISwapChain1, GetHwnd, uint32_t, obj *s, void **h) { memcpy(h, s->st + 12, 8); return 0; }
W64ADDR(IDXGISwapChain1, SetRotation, c_zero) W64ADDR(IDXGIAdapter1, EnumOutputs_, c_zero)
M(ID3D11DeviceContext1, DiscardView, void, obj *t, obj *v) {}
M(ID3D11DeviceContext1, DiscardResource, void, obj *t, obj *v) {}
M(ID3D11Device1, CreateBlendState1, uint32_t, obj *t, const uint32_t *d, obj **o) { uint32_t k[66] = {d[0], d[1]}; for (int i = 0; i < 8; i++) { const uint32_t *q = d + 2 + 10 * i; uint32_t v[8] = {q[0], q[2], q[3], q[4], q[5], q[6], q[7], q[9]}; memcpy(k + 2 + 8 * i, v, 32); } return mkstate(K_BLEND, "ID3D11BlendState", k, 264, o); }
M(ID3D11Device1, CreateRasterizerState1, uint32_t, obj *t, const void *d, obj **o) { return mkstate(K_RS, "ID3D11RasterizerState", d, 40, o); }

/* display modes and the small queries engines make at start */
static const uint32_t g_modes[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
static int nmodes(void) { CGSize z = w64_screen(); int n = 0; while (n < 5 && g_modes[n][0] <= z.width && g_modes[n][1] <= z.height) n++; return n ? n : 1; }
static void mode1(uint32_t *o, int i, uint32_t f) { uint32_t v[7] = {g_modes[i][0], g_modes[i][1], 60, 1, f ? f : 28, 1, 0}; memcpy(o, v, 28); }
M(IDXGIOutput, GetDisplayModeList, uint32_t, obj *t, uint32_t f, uint32_t fl, uint32_t *n, uint32_t *o) { int k = nmodes(); if (o) { uint32_t m = *n; for (uint32_t i = 0; i < m && i < (uint32_t)k; i++) mode1(o + 7 * i, i, f); if (m < (uint32_t)k) return 0x887a0003u; } *n = k; return 0; }
M(IDXGIOutput, FindClosestMatchingMode, uint32_t, obj *t, const uint32_t *m, uint32_t *o, void *dev) { memcpy(o, m, 28); if (!o[0] || !o[1]) mode1(o, nmodes() - 1, m[4]); if (!o[4]) o[4] = 28; if (!o[2]) { o[2] = 60; o[3] = 1; } o[5] = 1; return 0; }
M(IDXGIOutput, WaitForVBlank, uint32_t, obj *t) { usleep(16000); return 0; }
W64ADDR(IDXGIOutput, TakeOwnership, c_zero) W64ADDR(IDXGIOutput, ReleaseOwnership, c_zero) W64ADDR(IDXGIOutput, SetGammaControl, c_zero) W64ADDR(IDXGIAdapter1, CheckInterfaceSupport_, c_zero)
M(IDXGIOutput, GetGammaControlCapabilities, uint32_t, obj *t, uint8_t *o) { memset(o, 0, 4116); return 0; }
M(IDXGIOutput, GetFrameStatistics, uint32_t, obj *t, void *o) { memset(o, 0, 32); return 0x887a000bu; }
M(IDXGIAdapter1, CheckInterfaceSupport, uint32_t, obj *t, const void *g, uint64_t *v) { if (v) *v = 0x001f000f000d0000ull; return 0; }
M(IDXGIFactory1, IsCurrent, int, obj *t) { return 1; }
M(IDXGIFactory1, GetWindowAssociation, uint32_t, obj *t, void **h) { *h = 0; return 0; }
M(IDXGIFactory1, CreateSoftwareAdapter, uint32_t, obj *t, void *m, obj **o) { *o = 0; return 0x887a0002u; }
M(IDXGIFactory2, RegisterOcclusionStatusWindow, uint32_t, obj *t, void *w, uint32_t m, uint32_t *c) { *c = 1; return 0; }
W64ADDR(IDXGIFactory2, UnregisterOcclusionStatus, c_zero) W64ADDR(IDXGIFactory2, UnregisterStereoStatus, c_zero)
M(IDXGISwapChain, GetContainingOutput, uint32_t, obj *s, obj **o) { obj *f = fac(); c_release(f); *o = g_outp; c_addref(g_outp); return 0; }
M(IDXGISwapChain, GetFrameStatistics, uint32_t, obj *s, void *o) { memset(o, 0, 32); return 0x887a000bu; }
M(IDXGISwapChain, GetLastPresentCount, uint32_t, obj *s, uint32_t *n) { *n = 0; return 0; }
M(IDXGISwapChain1, GetFullscreenDesc, uint32_t, obj *s, uint32_t *d) { uint32_t v[5] = {60, 1, 1, 0, 1}; memcpy(d, v, 20); return 0; }
M(IDXGISwapChain1, IsTemporaryMonoSupported, int, obj *s) { return 0; }
M(IDXGIDevice1, GetMaximumFrameLatency, uint32_t, obj *t, uint32_t *n) { *n = 3; return 0; }
W64ADDR(IDXGIDevice1, SetGPUThreadPriority, c_zero)
M(IDXGIDevice1, GetGPUThreadPriority, uint32_t, obj *t, int *n) { *n = 0; return 0; }
W64(dxgi, CreateDXGIFactory2, uint32_t, uint32_t fl, const void *iid, obj **o) { *o = fac(); return 0; }
W64(dxgi, DXGIGetDebugInterface1, uint32_t, uint32_t fl, const void *iid, void **o) { *o = 0; return E_NOINTERFACE; }
M(ID3D11Device, CreateClassLinkage, uint32_t, obj *t, void **o) { *o = 0; return E_FAIL; }
M(ID3D11Device, CheckCounterInfo, void, obj *t, uint32_t *o) { memset(o, 0, 12); }
M(ID3D11Device, CreateDeferredContext, uint32_t, obj *t, uint32_t f, obj **o) { fprintf(stderr, "d3d11: deferred context refused\n"); *o = 0; return E_INVALIDARG; }
M(ID3D11Device1, GetImmediateContext1, void, obj *t, obj **o) { *o = g_ctx; c_addref(g_ctx); }
M(ID3D11DeviceContext, GetResourceMinLOD, float, obj *t, obj *r) { return 0; }
M(IDXGIOutput, GetDesc, uint32_t, obj *t, uint8_t *d) { memset(d, 0, 96); static const char nm[] = "\\\\.\\DISPLAY1"; for (int i = 0; nm[i]; i++) ((uint16_t *)d)[i] = nm[i]; CGSize z = w64_screen(); int32_t r[4] = {0, 0, z.width, z.height}; memcpy(d + 64, r, 16); uint32_t v[2] = {1, 1}; memcpy(d + 80, v, 8); uint64_t mon = 0x77; memcpy(d + 88, &mon, 8); return 0; }
M(ID3D11ShaderResourceView, GetDesc, void, obj *v, uint32_t *d) { memcpy(d, v->desc, 24); if (!d[0]) d[0] = v->vfmt; }
M(ID3D11RenderTargetView, GetDesc, void, obj *v, uint32_t *d) { memcpy(d, v->desc, 20); if (!d[0]) d[0] = v->vfmt; }
M(ID3D11UnorderedAccessView, GetDesc, void, obj *v, uint32_t *d) { memcpy(d, v->desc, 20); if (!d[0]) d[0] = v->vfmt; }
M(ID3D11SamplerState, GetDesc, void, obj *v, uint32_t *d) { memcpy(d, v->st, 52); }
M(ID3D11BlendState, GetDesc, void, obj *v, uint32_t *d) { memcpy(d, v->st, 264); }
M(ID3D11RasterizerState, GetDesc, void, obj *v, uint32_t *d) { memcpy(d, v->st, 40); }
M(ID3D11DepthStencilState, GetDesc, void, obj *v, uint32_t *d) { memcpy(d, v->st, 52); }

#include "d3d12.h"
int is12(void *dev) { return dev && ((t12 *)dev)->kind == T_QUEUE; }
void *sw12_buf(obj *s, uint32_t i) { sw12 *w = s->priv; if (i >= w->n) return 0; t_addref(w->b[i]); return w->b[i]; }

/* D3DCompile: HLSL source compiled at run time (OBS builds every effect this way). The app carries the vkd3d-shader
   compiler (LGPL, Wine's HLSL compiler; Contents/Helpers/hlslc, added by convert.sh when the program imports
   d3dcompiler), which writes the same DXBC the existing shader path turns into Metal. The result is an ID3DBlob;
   a failure returns the compiler's messages as the error blob, as Windows does. */
UNK(ID3D10Blob)
M(ID3D10Blob, GetBufferPointer, void *, obj *t) { return t->shadow; }
M(ID3D10Blob, GetBufferSize, uint64_t, obj *t) { return t->size; }
static obj *blob(const void *p, size_t n) { obj *o = mk(0, "ID3D10Blob", 0); o->shadow = malloc(n ? n : 1); if (n) memcpy(o->shadow, p, n); o->size = (uint32_t)n; return o; }
static char *slurp(const char *f, size_t *n) { FILE *h = fopen(f, "rb"); if (!h) return 0; fseek(h, 0, SEEK_END); long z = ftell(h); fseek(h, 0, SEEK_SET); char *b = malloc(z > 0 ? z : 1); *n = z > 0 && fread(b, 1, z, h) == (size_t)z ? (size_t)z : 0; fclose(h); return b; }
typedef struct { const char *name, *def; } shmacro;
static WINAPI64 uint32_t d3dcompile(const void *src, uint64_t n, const char *srcname, const shmacro *defs, void *inc, const char *entry, const char *target, uint32_t f1, uint32_t f2, obj **code, obj **errs) {
    if (code) *code = 0; if (errs) *errs = 0; if (!src || !target) return 0x80070057;
    static char tool[1024]; if (!tool[0]) snprintf(tool, sizeof tool, "%s/Contents/Helpers/hlslc", [NSBundle mainBundle].bundlePath.fileSystemRepresentation);
    char dir[256]; if (!confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof dir)) strcpy(dir, "/tmp/");
    static int seq; char in[400], out[400], log[400]; int k = __sync_add_and_fetch(&seq, 1);
    snprintf(in, sizeof in, "%sdaisy-hlsl-%d-%d.hlsl", dir, getpid(), k); snprintf(out, sizeof out, "%s.dxbc", in); snprintf(log, sizeof log, "%s.log", in);
    FILE *h = fopen(in, "wb"); if (!h) return 0x80004005;
    for (const shmacro *d = defs; d && d->name; d++) fprintf(h, "#define %s %s\n", d->name, d->def ? d->def : "1");
    fwrite(src, 1, n, h); fclose(h);
    /* Direct3D 9 feature levels of a shader model 4 profile (vs_4_0_level_9_3) compile as plain shader model 4 */
    char prof[32]; snprintf(prof, sizeof prof, "%s", target); char *lv = strstr(prof, "_level_"); if (lv) *lv = 0;
    char *argv[] = {tool, "-x", "hlsl", "-b", "dxbc-tpf", "-p", prof, "-e", (char *)(entry ? entry : "main"), "-o", out, in, 0};
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa); posix_spawn_file_actions_addopen(&fa, 2, log, O_WRONLY | O_CREAT | O_TRUNC, 0600); posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    pid_t pid; int st = -1; extern char **environ;
    if (posix_spawn(&pid, tool, &fa, 0, argv, environ) == 0) while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    posix_spawn_file_actions_destroy(&fa);
    size_t on = 0, ln = 0; char *ob = WIFEXITED(st) && !WEXITSTATUS(st) ? slurp(out, &on) : 0; char *lb = slurp(log, &ln);
    unlink(in); unlink(out); unlink(log);
    if (ob && on) { if (code) *code = blob(ob, on); else free(ob); if (errs && lb && ln) *errs = blob(lb, ln + 1); free(lb); return 0; }
    free(ob); fprintf(stderr, "d3d11: D3DCompile %s (%s) failed: %.*s\n", entry ? entry : "main", target, (int)(ln < 400 ? ln : 400), lb ? lb : "no compiler");
    if (errs) { const char *m = lb && ln ? lb : "DAISY: the HLSL compiler (Contents/Helpers/hlslc) is missing"; *errs = blob(m, strlen(m) + 1); }
    free(lb); return 0x80004005; }
/* every D3DCompiler version a program may ask for by name (OBS tries 49 down to 33) */
W64ADDR(d3dcompiler_47, D3DCompile, d3dcompile) W64ADDR(d3dcompiler_46, D3DCompile, d3dcompile) W64ADDR(d3dcompiler_43, D3DCompile, d3dcompile)
/* an empty blob of the size asked for: OBS builds its shader cache entries in one */
static WINAPI64 int32_t d3dcreateblob(uint64_t n, obj **o) { if (!o) return 0x80070057; *o = blob(0, 0); if (n) { free((*o)->shadow); (*o)->shadow = calloc(1, n); (*o)->size = (uint32_t)n; } return 0; }
W64ADDR(d3dcompiler_47, D3DCreateBlob, d3dcreateblob) W64ADDR(d3dcompiler_46, D3DCreateBlob, d3dcreateblob) W64ADDR(d3dcompiler_43, D3DCreateBlob, d3dcreateblob)
