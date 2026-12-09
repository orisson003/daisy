/* Selftest for w64/wic.c and w64/wpfgfx.c: the WIC calls WPF makes to show an Image, through the same *_Proxy exports
   WPF binds, on images ImageIO writes here with known pixels. Each arm is named for what it proves; the refusal arms
   (short buffer, rectangle outside, unknown bytes, second writer, indexed target) must fire.

   Build and run on a Mac (Mac calling convention, as daisynet builds the Windows layer for a .NET program):
     clang -DDAISY_MANAGED -fsanitize=address -g -O0 -I w64 tests/wpf/wic_test.c w64/wic.c w64/wpfgfx.c \
       -framework CoreFoundation -framework CoreGraphics -framework ImageIO -o build/wpf/wic_test && build/wpf/wic_test */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int32_t HR;
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } G;
typedef struct { int32_t x, y, w, h; } R;
#define PFG(n) {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, n}}
static const G F_I8 = PFG(0x04), F_G8 = PFG(0x08), F_BGR24 = PFG(0x0c), F_BGRA = PFG(0x0f), F_PBGRA = PFG(0x10);
static const G C_PNG = {0x1b7cfaf4, 0x713f, 0x473c, {0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf}};
static const G C_JPEG = {0x19e4a5aa, 0x5662, 0x4fc5, {0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57}};
static const G IID_PFI = {0xe8eda601, 0x3d48, 0x431a, {0xab, 0x44, 0x69, 0x05, 0x9b, 0xe8, 0x8b, 0xbe}};
static const G VENDOR = {0xf0e749ca, 0xedef, 0x4589, {0xa7, 0x3a, 0xee, 0x0e, 0x62, 0x6a, 0x2a, 0x2b}};

/* the exports under test, by their link names */
HR w_windowscodecs_WICCreateImagingFactory_Proxy(uint32_t, void **);
HR w_windowscodecs_IWICImagingFactory_CreateStream_Proxy(void *, void **);
HR w_windowscodecs_IWICStream_InitializeFromMemory_Proxy(void *, const void *, uint32_t);
HR w_windowscodecs_IWICImagingFactory_CreateDecoderFromStream_Proxy(void *, void *, const G *, int, void **);
HR w_windowscodecs_IWICImagingFactory_CreateDecoderFromFileHandle_Proxy(void *, uintptr_t, const G *, int, void **);
HR w_windowscodecs_IWICBitmapDecoder_GetFrameCount_Proxy(void *, uint32_t *);
HR w_windowscodecs_IWICBitmapDecoder_GetFrame_Proxy(void *, uint32_t, void **);
HR w_windowscodecs_IWICBitmapDecoder_GetDecoderInfo_Proxy(void *, void **);
HR w_windowscodecs_IWICBitmapCodecInfo_GetContainerFormat_Proxy(void *, G *);
HR w_windowscodecs_IWICBitmapCodecInfo_DoesSupportMultiframe_Proxy(void *, int *);
HR w_windowscodecs_IWICBitmapSource_GetSize_Proxy(void *, uint32_t *, uint32_t *);
HR w_windowscodecs_IWICBitmapSource_GetPixelFormat_Proxy(void *, G *);
HR w_windowscodecs_IWICBitmapSource_GetResolution_Proxy(void *, double *, double *);
HR w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(void *, const R *, uint32_t, uint32_t, void *);
HR w_windowscodecs_IWICBitmapSource_CopyPalette_Proxy(void *, void *);
HR w_windowscodecs_IWICImagingFactory_CreateFormatConverter_Proxy(void *, void **);
HR w_windowscodecs_IWICFormatConverter_Initialize_Proxy(void *, void *, const G *, int, void *, double, int);
HR w_windowscodecs_IWICImagingFactory_CreateBitmapScaler_Proxy(void *, void **);
HR w_windowscodecs_IWICBitmapScaler_Initialize_Proxy(void *, void *, uint32_t, uint32_t, int);
HR w_windowscodecs_IWICImagingFactory_CreateBitmapClipper_Proxy(void *, void **);
HR w_windowscodecs_IWICBitmapClipper_Initialize_Proxy(void *, void *, const R *);
HR w_windowscodecs_IWICImagingFactory_CreateBitmapFlipRotator_Proxy(void *, void **);
HR w_windowscodecs_IWICBitmapFlipRotator_Initialize_Proxy(void *, void *, int);
HR w_windowscodecs_IWICImagingFactory_CreateBitmap_Proxy(void *, uint32_t, uint32_t, const G *, int, void **);
HR w_windowscodecs_IWICImagingFactory_CreateBitmapFromMemory_Proxy(void *, uint32_t, uint32_t, const G *, uint32_t, uint32_t, const void *, void **);
HR w_windowscodecs_IWICBitmap_Lock_Proxy(void *, const R *, uint32_t, void **);
HR w_windowscodecs_IWICBitmapLock_GetDataPointer_STA_Proxy(void *, uint32_t *, uint8_t **);
HR w_windowscodecs_IWICBitmapLock_GetStride_Proxy(void *, uint32_t *);
HR w_windowscodecs_IWICImagingFactory_CreateComponentInfo_Proxy(void *, const G *, void **);
HR w_windowscodecs_IWICPixelFormatInfo_GetBitsPerPixel_Proxy(void *, uint32_t *);
HR w_windowscodecs_IWICPixelFormatInfo_GetChannelCount_Proxy(void *, uint32_t *);
HR w_windowscodecs_IWICPixelFormatInfo_GetChannelMask_Proxy(void *, uint32_t, uint32_t, uint8_t *, uint32_t *);
HR w_windowscodecs_IWICImagingFactory_CreatePalette_Proxy(void *, void **);
HR w_windowscodecs_IWICPalette_GetColorCount_Proxy(void *, uint32_t *);
HR w_windowscodecs_IWICPalette_GetColors_Proxy(void *, uint32_t, uint32_t *, uint32_t *);
uint32_t w_wpfgfx_cor3_MILRelease(void *);
uint32_t w_wpfgfx_cor3_MILAddRef(void *);
HR w_wpfgfx_cor3_MILQueryInterface(void *, const G *, void **);
HR w_wpfgfx_cor3_MILCreateStreamFromStreamDescriptor(const void *, void **);

/* k32.c's path mapping, which wic.c's CreateDecoderFromFilename uses; this test opens no Windows paths */
int w64_hpath(const char *w, char *o, int n) { return 0; }

static int ok, bad;
static void arm(const char *name, int cond, const char *fmt, ...) {
    char got[256]; va_list ap; va_start(ap, fmt); vsnprintf(got, sizeof got, fmt, ap); va_end(ap);
    printf("%s %s (got %s)\n", cond ? "ok  " : "FAIL", name, got); if (cond) ok++; else bad++;
}

/* an image file of w x h pixels, made by ImageIO from bytes in `layout` */
static CFDataRef encode(CFStringRef type, const uint8_t *px, int w, int h, int comps, CGBitmapInfo bi, double dpi, int frames) {
    CGColorSpaceRef cs = comps == 1 ? CGColorSpaceCreateDeviceGray() : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CFDataRef src = CFDataCreate(0, px, w * h * comps);
    CGDataProviderRef dp = CGDataProviderCreateWithCFData(src);
    CGImageRef im = CGImageCreate(w, h, 8, 8 * comps, w * comps, cs, bi, dp, 0, 0, kCGRenderingIntentDefault);
    CFMutableDataRef out = CFDataCreateMutable(0, 0);
    CGImageDestinationRef d = CGImageDestinationCreateWithData(out, type, frames, 0);
    CFDictionaryRef props = 0;
    if (dpi) {
        CFNumberRef n = CFNumberCreate(0, kCFNumberDoubleType, &dpi); const void *k[] = {kCGImagePropertyDPIWidth, kCGImagePropertyDPIHeight}, *v[] = {n, n};
        props = CFDictionaryCreate(0, k, v, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks); CFRelease(n);
    }
    for (int i = 0; i < frames; i++) {   /* later frames inverted: ImageIO folds identical GIF frames into one */
        CGImageRef fi = im;
        if (i) {
            CFMutableDataRef inv = CFDataCreateMutableCopy(0, 0, src); uint8_t *q = CFDataGetMutableBytePtr(inv);
            for (CFIndex k = 0; k < CFDataGetLength(inv); k++) q[k] = (uint8_t)~q[k];
            CGDataProviderRef ip = CGDataProviderCreateWithCFData(inv);
            fi = CGImageCreate(w, h, 8, 8 * comps, w * comps, cs, bi, ip, 0, 0, kCGRenderingIntentDefault);
            CGDataProviderRelease(ip); CFRelease(inv);
        }
        CGImageDestinationAddImage(d, fi, props);
        if (fi != im) CGImageRelease(fi);
    }
    if (!CGImageDestinationFinalize(d)) { fprintf(stderr, "encode failed\n"); exit(2); }
    if (props) CFRelease(props);
    CFRelease(d); CGImageRelease(im); CGDataProviderRelease(dp); CFRelease(src); CGColorSpaceRelease(cs);
    return out;
}
static void *fac;
static HR decode(CFDataRef d, void **dec) {
    void *st; HR hr = w_windowscodecs_IWICImagingFactory_CreateStream_Proxy(fac, &st); if (hr) return hr;
    hr = w_windowscodecs_IWICStream_InitializeFromMemory_Proxy(st, CFDataGetBytePtr(d), (uint32_t)CFDataGetLength(d));
    if (!hr) hr = w_windowscodecs_IWICImagingFactory_CreateDecoderFromStream_Proxy(fac, st, &VENDOR, 0, dec);
    w_wpfgfx_cor3_MILRelease(st); return hr;
}
static void *frame0(void *dec) { void *f = 0; w_windowscodecs_IWICBitmapDecoder_GetFrame_Proxy(dec, 0, &f); return f; }
static int same_guid(const G *a, const G *b) { return !memcmp(a, b, sizeof *a); }

/* a .NET Stream as WPF describes it: the callbacks get the descriptor first */
typedef struct { void *fn[14]; void *handle; } SD;
static const uint8_t *sd_buf; static uint32_t sd_len, sd_pos; static int sd_disposed, sd_reads;
static void sd_dispose(SD *s) { sd_disposed++; }
static HR sd_read(SD *s, uint8_t *b, uint32_t n, uint32_t *got) {
    sd_reads++; uint32_t k = sd_len - sd_pos < n ? sd_len - sd_pos : n; memcpy(b, sd_buf + sd_pos, k); sd_pos += k; *got = k; return 0;
}

/* a bitmap source this layer did not make: 2 x 1 premultiplied BGRA, counting the reads that reach it */
static int foreign_reads;
static HR fq(void *t, const G *iid, void **o) { *o = 0; return (HR)0x80004002; }
static uint32_t fone(void *t) { return 1; }
static HR fsize(void *t, uint32_t *w, uint32_t *h) { *w = 2; *h = 1; return 0; }
static HR ffmt(void *t, G *g) { *g = F_PBGRA; return 0; }
static HR fres(void *t, double *x, double *y) { *x = *y = 96; return 0; }
static HR fpal(void *t, void *p) { return (HR)0x88982F45; }
static HR fcopy(void *t, const R *r, uint32_t stride, uint32_t size, uint8_t *b) {
    static const uint8_t px[8] = {64, 32, 0, 128, 10, 20, 30, 255}; foreign_reads++;
    int x = r ? r->x : 0, w = r ? r->w : 2; memcpy(b, px + 4 * x, 4 * w); return 0;
}
static void *fvt[] = {fq, fone, fone, fsize, ffmt, fres, fpal, fcopy};
static void **fobj = fvt;
static void *foreign = &fobj;   /* a COM object is a pointer to its vtable pointer */

int main(void) {
    HR hr; uint32_t w = 0, h = 0, n = 0; G g; uint8_t b[256];
    hr = w_windowscodecs_WICCreateImagingFactory_Proxy(0x237, &fac);
    arm("the factory is made, as WPF's ImagingFactory makes it", !hr && fac, "hr %08x", hr);

    /* 3 x 2 RGBA, not premultiplied, three alpha levels */
    static const uint8_t rgba[24] = {255, 0, 0, 255, 0, 255, 0, 128, 0, 0, 255, 64, 10, 20, 30, 255, 200, 100, 50, 64, 1, 2, 3, 255};
    CFDataRef png = encode(CFSTR("public.png"), rgba, 3, 2, 4, kCGImageAlphaLast | kCGBitmapByteOrderDefault, 0, 1);
    void *dec = 0, *fr = 0, *info = 0;
    hr = decode(png, &dec);
    arm("a PNG stream decodes", !hr && dec, "hr %08x", hr);
    w_windowscodecs_IWICBitmapDecoder_GetDecoderInfo_Proxy(dec, &info);
    memset(&g, 0, sizeof g); w_windowscodecs_IWICBitmapCodecInfo_GetContainerFormat_Proxy(info, &g);
    arm("the decoder names the PNG container, which is how WPF picks PngBitmapDecoder", same_guid(&g, &C_PNG), "%08x", g.a);
    int multi = -1; w_windowscodecs_IWICBitmapCodecInfo_DoesSupportMultiframe_Proxy(info, &multi);
    arm("PNG is single-frame", multi == 0, "%d", multi);
    w_wpfgfx_cor3_MILRelease(info);
    w_windowscodecs_IWICBitmapDecoder_GetFrameCount_Proxy(dec, &n); fr = frame0(dec);
    w_windowscodecs_IWICBitmapSource_GetSize_Proxy(fr, &w, &h); w_windowscodecs_IWICBitmapSource_GetPixelFormat_Proxy(fr, &g);
    arm("one frame, 3 x 2, in 32bppBGRA (a Windows PNG decoder's format for RGBA)", n == 1 && w == 3 && h == 2 && same_guid(&g, &F_BGRA),
        "%u frames %ux%u fmt byte %02x", n, w, h, g.d[7]);
    memset(b, 0xee, sizeof b); hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(fr, 0, 12, 24, b);
    static const uint8_t bgra[24] = {0, 0, 255, 255, 0, 255, 0, 128, 255, 0, 0, 64, 30, 20, 10, 255, 50, 100, 200, 64, 3, 2, 1, 255};
    arm("CopyPixels returns the file's own bytes as BGRA, not premultiplied, alpha 64 and 128 untouched", !hr && !memcmp(b, bgra, 24),
        "hr %08x px1 %u,%u,%u,%u px4 %u,%u,%u,%u", hr, b[4], b[5], b[6], b[7], b[16], b[17], b[18], b[19]);
    hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(fr, 0, 12, 23, b);
    arm("a buffer one byte short is refused with WINCODEC_ERR_INSUFFICIENTBUFFER", hr == (HR)0x88982F8C, "%08x", hr);
    R out = {2, 1, 2, 1}; hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(fr, &out, 8, 8, b);
    arm("a rectangle past the right edge is refused with E_INVALIDARG", hr == (HR)0x80070057, "%08x", hr);
    hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(fr, 0, 8, 64, b);
    arm("a stride shorter than a row is refused with E_INVALIDARG", hr == (HR)0x80070057, "%08x", hr);

    /* conversion */
    void *cv = 0; w_windowscodecs_IWICImagingFactory_CreateFormatConverter_Proxy(fac, &cv);
    hr = w_windowscodecs_IWICFormatConverter_Initialize_Proxy(cv, fr, &F_PBGRA, 0, 0, 0.0, 0);
    memset(b, 0, sizeof b); if (!hr) hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(cv, 0, 12, 24, b);
    arm("BGRA -> PBGRA premultiplies: green 255 at alpha 128 becomes 128, red 200 at alpha 64 becomes 50", !hr && b[5] == 128 && b[7] == 128 && b[18] == 50 && b[19] == 64,
        "hr %08x g %u a %u r %u a %u", hr, b[5], b[7], b[18], b[19]);
    w_wpfgfx_cor3_MILRelease(cv);
    void *cv2 = 0; w_windowscodecs_IWICImagingFactory_CreateFormatConverter_Proxy(fac, &cv2);
    hr = w_windowscodecs_IWICFormatConverter_Initialize_Proxy(cv2, fr, &F_I8, 0, 0, 0.0, 0);
    arm("a converter to 8bppIndexed (needs a palette search, not built) is refused, not faked", hr == (HR)0x88982F80, "%08x", hr);
    w_wpfgfx_cor3_MILRelease(cv2);

    /* clipping */
    void *cl = 0; R cr = {1, 0, 2, 2}; w_windowscodecs_IWICImagingFactory_CreateBitmapClipper_Proxy(fac, &cl);
    hr = w_windowscodecs_IWICBitmapClipper_Initialize_Proxy(cl, fr, &cr);
    memset(b, 0, sizeof b); if (!hr) hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(cl, 0, 8, 16, b);
    arm("the clipper returns the pixels of its rectangle", !hr && !memcmp(b, bgra + 4, 8) && !memcmp(b + 8, bgra + 16, 8), "hr %08x first %u,%u,%u,%u", hr, b[0], b[1], b[2], b[3]);
    w_wpfgfx_cor3_MILRelease(cl);

    /* the frame outlives its decoder: WPF lets go of the decoder and keeps the frame */
    w_wpfgfx_cor3_MILRelease(dec);
    memset(b, 0, sizeof b); hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(fr, 0, 12, 24, b);
    arm("a frame still reads after its decoder is released", !hr && !memcmp(b, bgra, 24), "hr %08x", hr);
    w_wpfgfx_cor3_MILRelease(fr);

    /* opaque, grey, DPI, JPEG, GIF */
    static const uint8_t rgb[12] = {1, 2, 3, 40, 50, 60, 70, 80, 90, 250, 251, 252};
    CFDataRef opq = encode(CFSTR("public.png"), rgb, 2, 2, 3, kCGImageAlphaNone, 144, 1);
    decode(opq, &dec); fr = frame0(dec); g = (G){0};
    w_windowscodecs_IWICBitmapSource_GetPixelFormat_Proxy(fr, &g); memset(b, 0, sizeof b);
    hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(fr, 0, 6, 12, b);
    arm("an opaque PNG reads as 24bppBGR with its bytes in BGR order", same_guid(&g, &F_BGR24) && !hr && b[0] == 3 && b[1] == 2 && b[2] == 1 && b[11] == 250,
        "fmt %02x hr %08x %u,%u,%u", g.d[7], hr, b[0], b[1], b[2]);
    double dx = 0, dy = 0; w_windowscodecs_IWICBitmapSource_GetResolution_Proxy(fr, &dx, &dy);
    arm("the PNG's 144 dpi is reported, not 96", dx > 143.9 && dx < 144.1 && dy > 143.9 && dy < 144.1, "%.2f x %.2f", dx, dy);
    w_wpfgfx_cor3_MILRelease(fr); w_wpfgfx_cor3_MILRelease(dec);
    static const uint8_t grey[4] = {0, 85, 170, 255};
    CFDataRef gp = encode(CFSTR("public.png"), grey, 2, 2, 1, kCGImageAlphaNone, 0, 1);
    decode(gp, &dec); fr = frame0(dec); g = (G){0};
    w_windowscodecs_IWICBitmapSource_GetPixelFormat_Proxy(fr, &g); memset(b, 0, sizeof b);
    hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(fr, 0, 2, 4, b);
    arm("a grey PNG reads as 8bppGray with its bytes", same_guid(&g, &F_G8) && !hr && !memcmp(b, grey, 4), "fmt %02x %u,%u,%u,%u", g.d[7], b[0], b[1], b[2], b[3]);
    w_wpfgfx_cor3_MILRelease(fr); w_wpfgfx_cor3_MILRelease(dec);
    uint8_t flat[8 * 8 * 3]; for (int i = 0; i < 192; i++) flat[i] = (uint8_t)(i % 3 == 0 ? 200 : 40);
    CFDataRef jpg = encode(CFSTR("public.jpeg"), flat, 8, 8, 3, kCGImageAlphaNone, 0, 1);
    hr = decode(jpg, &dec); info = 0; g = (G){0};
    if (!hr) { w_windowscodecs_IWICBitmapDecoder_GetDecoderInfo_Proxy(dec, &info); w_windowscodecs_IWICBitmapCodecInfo_GetContainerFormat_Proxy(info, &g); }
    fr = dec ? frame0(dec) : 0; G jf = {0}; if (fr) { w_windowscodecs_IWICBitmapSource_GetSize_Proxy(fr, &w, &h); w_windowscodecs_IWICBitmapSource_GetPixelFormat_Proxy(fr, &jf); }
    arm("a JPEG decodes as the JPEG container, 8 x 8, 24bppBGR", !hr && same_guid(&g, &C_JPEG) && w == 8 && h == 8 && same_guid(&jf, &F_BGR24),
        "hr %08x %ux%u fmt %02x", hr, w, h, jf.d[7]);
    if (fr) w_wpfgfx_cor3_MILRelease(fr);
    if (info) w_wpfgfx_cor3_MILRelease(info);
    if (dec) w_wpfgfx_cor3_MILRelease(dec);
    CFDataRef gif = encode(CFSTR("com.compuserve.gif"), rgb, 2, 2, 3, kCGImageAlphaNone, 0, 2);
    decode(gif, &dec); n = 0; w_windowscodecs_IWICBitmapDecoder_GetFrameCount_Proxy(dec, &n);
    void *f9 = (void *)1; hr = w_windowscodecs_IWICBitmapDecoder_GetFrame_Proxy(dec, 2, &f9);
    arm("a two-frame GIF has two frames, and asking for a third is refused", n == 2 && hr == (HR)0x80070057 && !f9, "%u frames, hr %08x", n, hr);
    w_wpfgfx_cor3_MILRelease(dec);
    static const uint8_t junk[64] = "this is not an image file, whatever its name says...";
    CFDataRef jd = CFDataCreate(0, junk, sizeof junk); dec = (void *)1;
    hr = decode(jd, &dec);
    arm("bytes no decoder knows are refused with WINCODEC_ERR_COMPONENTNOTFOUND", hr == (HR)0x88982F50 && !dec, "%08x", hr);

    /* the file handle WPF passes is a descriptor here */
    char path[] = "/tmp/daisy-wic-XXXXXX"; int fd = mkstemp(path);
    write(fd, CFDataGetBytePtr(png), CFDataGetLength(png)); dec = 0;
    hr = w_windowscodecs_IWICImagingFactory_CreateDecoderFromFileHandle_Proxy(fac, (uintptr_t)fd, &VENDOR, 0, &dec);
    fr = dec ? frame0(dec) : 0; memset(b, 0, sizeof b);
    HR h2 = fr ? w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(fr, 0, 12, 24, b) : -1;
    arm("a POSIX descriptor (FileStream.SafeFileHandle on the Mac runtime) decodes like the stream", !hr && !h2 && !memcmp(b, bgra, 24), "hr %08x %08x", hr, h2);
    if (fr) w_wpfgfx_cor3_MILRelease(fr);
    if (dec) w_wpfgfx_cor3_MILRelease(dec);
    close(fd); unlink(path);

    /* a .NET Stream through wpfgfx's StreamDescriptor */
    SD sd = {{0}}; sd.fn[0] = sd_dispose; sd.fn[1] = sd_read; sd.handle = (void *)0x1234;
    sd_buf = CFDataGetBytePtr(png); sd_len = (uint32_t)CFDataGetLength(png); sd_pos = 0;
    void *ms = 0; hr = w_wpfgfx_cor3_MILCreateStreamFromStreamDescriptor(&sd, &ms);
    memset(&sd, 0, sizeof sd);   /* the marshalled descriptor dies with the call: the stream must hold a copy */
    dec = 0; if (!hr) hr = w_windowscodecs_IWICImagingFactory_CreateDecoderFromStream_Proxy(fac, ms, &VENDOR, 0, &dec);
    fr = dec ? frame0(dec) : 0; memset(b, 0, sizeof b);
    h2 = fr ? w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(fr, 0, 12, 24, b) : -1;
    arm("a .NET Stream behind a StreamDescriptor decodes through its Read callback", !hr && !h2 && sd_reads > 0 && !memcmp(b, bgra, 24), "hr %08x reads %d", hr, sd_reads);
    uint32_t left = w_wpfgfx_cor3_MILRelease(ms);
    arm("the stream lives while the decoder is not holding it, and its last Release disposes the descriptor once", left == 0 && sd_disposed == 1, "refs %u disposed %d", left, sd_disposed);
    if (fr) w_wpfgfx_cor3_MILRelease(fr);
    if (dec) w_wpfgfx_cor3_MILRelease(dec);

    /* a source from outside: the converter pulls through its vtable */
    void *cf = 0; w_windowscodecs_IWICImagingFactory_CreateFormatConverter_Proxy(fac, &cf);
    hr = w_windowscodecs_IWICFormatConverter_Initialize_Proxy(cf, foreign, &F_BGRA, 0, 0, 0.0, 0);
    memset(b, 0, sizeof b); if (!hr) hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(cf, 0, 8, 8, b);
    arm("a converter over a source it did not make reads it through the vtable and unpremultiplies (64 at alpha 128 -> 128)",
        !hr && foreign_reads > 0 && b[0] == 128 && b[1] == 64 && b[3] == 128, "hr %08x reads %d px %u,%u,%u,%u", hr, foreign_reads, b[0], b[1], b[2], b[3]);
    w_wpfgfx_cor3_MILRelease(cf);

    /* bitmaps, locks, scaler, rotator */
    static const uint8_t two[8] = {1, 2, 3, 255, 9, 8, 7, 255};
    void *bm = 0; hr = w_windowscodecs_IWICImagingFactory_CreateBitmapFromMemory_Proxy(fac, 2, 1, &F_BGRA, 8, 8, two, &bm);
    void *sc = 0; w_windowscodecs_IWICImagingFactory_CreateBitmapScaler_Proxy(fac, &sc);
    if (!hr) hr = w_windowscodecs_IWICBitmapScaler_Initialize_Proxy(sc, bm, 4, 2, 0);
    memset(b, 0, sizeof b); if (!hr) hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(sc, 0, 16, 32, b);
    arm("nearest-neighbour scaling 2x1 -> 4x2 repeats each pixel exactly",
        !hr && !memcmp(b, two, 4) && !memcmp(b + 4, two, 4) && !memcmp(b + 8, two + 4, 4) && !memcmp(b + 16, b, 16), "hr %08x %u %u %u", hr, b[0], b[4], b[8]);
    w_wpfgfx_cor3_MILRelease(sc); w_wpfgfx_cor3_MILRelease(bm);
    uint8_t solid[16]; for (int i = 0; i < 16; i += 4) { solid[i] = 40; solid[i + 1] = 90; solid[i + 2] = 160; solid[i + 3] = 255; }
    w_windowscodecs_IWICImagingFactory_CreateBitmapFromMemory_Proxy(fac, 2, 2, &F_BGRA, 8, 16, solid, &bm);
    w_windowscodecs_IWICImagingFactory_CreateBitmapScaler_Proxy(fac, &sc);
    hr = w_windowscodecs_IWICBitmapScaler_Initialize_Proxy(sc, bm, 5, 3, 4);
    memset(b, 0, sizeof b); if (!hr) hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(sc, 0, 20, 60, b);
    int flatok = !hr; for (int i = 0; i < 60; i += 4) flatok &= b[i] == 40 && b[i + 1] == 90 && b[i + 2] == 160 && b[i + 3] == 255;
    arm("high-quality scaling of a flat colour keeps every pixel exactly that colour", flatok, "hr %08x first %u,%u,%u,%u", hr, b[0], b[1], b[2], b[3]);
    w_wpfgfx_cor3_MILRelease(sc); w_wpfgfx_cor3_MILRelease(bm);
    static const uint8_t g23[6] = {0, 1, 10, 11, 20, 21};   /* 2 wide, 3 tall: value 10*y + x */
    w_windowscodecs_IWICImagingFactory_CreateBitmapFromMemory_Proxy(fac, 2, 3, &F_G8, 2, 6, g23, &bm);
    void *rot = 0; w_windowscodecs_IWICImagingFactory_CreateBitmapFlipRotator_Proxy(fac, &rot);
    hr = w_windowscodecs_IWICBitmapFlipRotator_Initialize_Proxy(rot, bm, 1);
    w = h = 0; w_windowscodecs_IWICBitmapSource_GetSize_Proxy(rot, &w, &h); memset(b, 0, sizeof b);
    if (!hr) hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(rot, 0, 3, 6, b);
    arm("a 90-degree clockwise turn makes 2x3 into 3x2 with the bottom-left pixel at the top-left",
        !hr && w == 3 && h == 2 && b[0] == 20 && b[1] == 10 && b[2] == 0 && b[3] == 21 && b[5] == 1, "hr %08x %ux%u %u %u %u / %u %u %u", hr, w, h, b[0], b[1], b[2], b[3], b[4], b[5]);
    w_wpfgfx_cor3_MILRelease(rot); w_wpfgfx_cor3_MILRelease(bm);
    hr = w_windowscodecs_IWICImagingFactory_CreateBitmap_Proxy(fac, 4, 4, &F_PBGRA, 1, &bm);
    void *lk = 0, *lk2 = (void *)1, *lk3 = (void *)1; uint8_t *p = 0; uint32_t sz = 0, stride = 0;
    if (!hr) hr = w_windowscodecs_IWICBitmap_Lock_Proxy(bm, 0, 2, &lk);
    if (!hr) { w_windowscodecs_IWICBitmapLock_GetDataPointer_STA_Proxy(lk, &sz, &p); w_windowscodecs_IWICBitmapLock_GetStride_Proxy(lk, &stride); p[stride + 4] = 0x5a; }
    HR again = w_windowscodecs_IWICBitmap_Lock_Proxy(bm, 0, 2, &lk2), rd = w_windowscodecs_IWICBitmap_Lock_Proxy(bm, 0, 1, &lk3);
    arm("while a writer holds the lock a second writer and a reader are refused with WINCODEC_ERR_ALREADYLOCKED",
        !hr && again == (HR)0x88982F0D && rd == (HR)0x88982F0D && !lk2 && !lk3, "hr %08x again %08x read %08x", hr, again, rd);
    if (lk) w_wpfgfx_cor3_MILRelease(lk);
    memset(b, 0, sizeof b); hr = w_windowscodecs_IWICBitmapSource_CopyPixels_Proxy(bm, 0, 16, 64, b);
    HR r1 = w_windowscodecs_IWICBitmap_Lock_Proxy(bm, 0, 1, &lk2), r2 = w_windowscodecs_IWICBitmap_Lock_Proxy(bm, 0, 1, &lk3);
    arm("a write through the lock is what CopyPixels returns after it, and two readers may share", !hr && b[20] == 0x5a && sz >= 64 && !r1 && !r2,
        "hr %08x byte %02x size %u readers %08x %08x", hr, b[20], sz, r1, r2);
    if (!r1) w_wpfgfx_cor3_MILRelease(lk2);
    if (!r2) w_wpfgfx_cor3_MILRelease(lk3);
    w_wpfgfx_cor3_MILRelease(bm);

    /* pixel format information, the way PixelFormat asks for it */
    void *ci = 0, *pfi = 0; uint32_t bpp = 0, ch = 0; uint8_t mask[8] = {0}; uint32_t got = 0;
    hr = w_windowscodecs_IWICImagingFactory_CreateComponentInfo_Proxy(fac, &F_PBGRA, &ci);
    if (!hr) hr = w_wpfgfx_cor3_MILQueryInterface(ci, &IID_PFI, &pfi);
    if (!hr) { w_windowscodecs_IWICPixelFormatInfo_GetBitsPerPixel_Proxy(pfi, &bpp); w_windowscodecs_IWICPixelFormatInfo_GetChannelCount_Proxy(pfi, &ch);
               hr = w_windowscodecs_IWICPixelFormatInfo_GetChannelMask_Proxy(pfi, 2, 8, mask, &got); }
    arm("32bppPBGRA: 32 bits, 4 channels, channel 2 (red) is byte 2", !hr && bpp == 32 && ch == 4 && got == 4 && mask[2] == 0xff && !mask[0] && !mask[1] && !mask[3],
        "hr %08x bpp %u ch %u mask %02x%02x%02x%02x", hr, bpp, ch, mask[0], mask[1], mask[2], mask[3]);
    if (pfi) w_wpfgfx_cor3_MILRelease(pfi);
    if (ci) w_wpfgfx_cor3_MILRelease(ci);
    G nobody = {0x12345678, 1, 2, {3, 4, 5, 6, 7, 8, 9, 10}}; ci = (void *)1;
    hr = w_windowscodecs_IWICImagingFactory_CreateComponentInfo_Proxy(fac, &nobody, &ci);
    arm("component info for an unknown id is refused with WINCODEC_ERR_COMPONENTNOTFOUND", hr == (HR)0x88982F50 && !ci, "%08x", hr);

    uint32_t last = w_wpfgfx_cor3_MILRelease(fac);
    arm("the factory's last MILRelease reports 0 references", last == 0, "%u", last);
    CFRelease(png); CFRelease(opq); CFRelease(gp); CFRelease(jpg); CFRelease(gif); CFRelease(jd);
    printf("%d ok, %d failed\n", ok, bad);
    return bad != 0;
}
