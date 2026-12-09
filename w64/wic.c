/* Windows Imaging Component (windowscodecs.dll) over ImageIO: decoders, bitmaps, format conversion, scaling,
   clipping, rotation, palettes and pixel-format information.

   WPF reaches WIC only through the flat *_Proxy exports of windowscodecs.dll (System.Windows.Media.Imaging:
   BitmapDecoder, BitmapSource, FormatConvertedBitmap, TransformedBitmap, CroppedBitmap). A proxy does nothing but call
   the interface method through the object's vtable, exactly as Windows' own proxies do, so every object here is a real
   COM object: vtable first, IUnknown in slots 0-2, the interface's methods in wincodec.h order after them. That keeps
   three callers working with one implementation: the proxies, a program that calls the vtable itself (a game using
   IWICImagingFactory), and wpfgfx (MILAddRef/MILRelease/MILQueryInterface in wpfgfx.c, and later the compositor
   pulling pixels from a CWICWrapperBitmap).

   Sources are pulled, not pushed: a converter, scaler, clipper or rotator asks its source for pixels through the
   source's vtable (CopyPixels), so it works over a source it did not create (a WPF-side IWICBitmapSource, a program's
   own). Pixels move in the source's pixel format; conversion goes through one canonical row, BGRA 8 bits per channel,
   not premultiplied, the same way WIC converts between unrelated formats.

   Decoding: ImageIO hands back a CGImage. When its bytes are 8 bits per channel RGB(A), grey or indexed, they are
   read as they are (no colour management, which is what WIC does) and reported in the WIC format a Windows decoder
   reports for that file: 32bppBGRA for a PNG with alpha, 24bppBGR for an opaque PNG or JPEG, 8bppGray, 8bppIndexed.
   Anything else (16-bit, float, CMYK) is drawn into 32bppPBGRA. Known differences from Windows, each a later step:
   16-bit PNGs read as 8 bits (Windows: 64bppRGBA/48bppRGB); GIF frames come composited at full size (Windows:
   raw sub-frames plus metadata); metadata readers, colour contexts and encoders are not provided and say so with
   WINCODEC_ERR_UNSUPPORTEDOPERATION / WINCODEC_ERR_COMPONENTNOTFOUND. */
#ifndef DAISY_W32
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "w64.h"

typedef int32_t HR;
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } wguid;
typedef struct { int32_t x, y, w, h; } wrect;
enum { S_OK_ = 0, S_FALSE_ = 1 };
#define E_NOTIMPL_ ((HR)0x80004001)
#define E_NOINTERFACE_ ((HR)0x80004002)
#define E_POINTER_ ((HR)0x80004003)
#define E_FAIL_ ((HR)0x80004005)
#define E_OUTOFMEMORY_ ((HR)0x8007000E)
#define E_INVALIDARG_ ((HR)0x80070057)
#define WE_WRONGSTATE ((HR)0x88982F04)
#define WE_VALUEOUTOFRANGE ((HR)0x88982F05)
#define WE_UNKNOWNIMAGEFORMAT ((HR)0x88982F07)
#define WE_NOTINITIALIZED ((HR)0x88982F0C)
#define WE_ALREADYLOCKED ((HR)0x88982F0D)
#define WE_CODECNOTHUMBNAIL ((HR)0x88982F44)
#define WE_PALETTEUNAVAILABLE ((HR)0x88982F45)
#define WE_COMPONENTNOTFOUND ((HR)0x88982F50)
#define WE_BADIMAGE ((HR)0x88982F60)
#define WE_UNSUPPORTEDPIXELFORMAT ((HR)0x88982F80)
#define WE_UNSUPPORTEDOPERATION ((HR)0x88982F81)
#define WE_INSUFFICIENTBUFFER ((HR)0x88982F8C)

static int geq(const wguid *x, const wguid *y) { return x && y && !memcmp(x, y, sizeof *x); }
/* a method of another COM object (maybe the program's): through its vtable, in the program's convention */
#define VT(o, i) ((*(void ***)(o))[i])

/* ---------------------------------------------------------------- interface ids */
#define WICIID(n) {n, 0xa8f2, 0x4877, {0xba, 0x0a, 0xfd, 0x2b, 0x66, 0x45, 0xfb, 0x94}}
static const wguid IID_IUnknown_ = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const wguid IID_ISource = WICIID(0x120), IID_IBitmap = WICIID(0x121), IID_ILock = WICIID(0x123),
    IID_IPalette = WICIID(0x40), IID_IConverter = WICIID(0x301), IID_IScaler = WICIID(0x302);
static const wguid IID_IClipper = {0xe4fbcf03, 0x223d, 0x4e81, {0x93, 0x33, 0xd6, 0x35, 0x55, 0x6d, 0xd1, 0xb5}};
static const wguid IID_IFlip = {0x5009834f, 0x2d6a, 0x41ce, {0x9e, 0x1b, 0x17, 0xc5, 0xaf, 0xf7, 0xa7, 0x82}};
static const wguid IID_IDecoder = {0x9edde9e7, 0x8dee, 0x47ea, {0x99, 0xdf, 0xe6, 0xfa, 0xf2, 0xed, 0x44, 0xbf}};
static const wguid IID_IFrame = {0x3b16811b, 0x6a43, 0x4ec9, {0xa8, 0x13, 0x3d, 0x93, 0x0c, 0x13, 0xb9, 0x40}};
static const wguid IID_IFactory = {0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
static const wguid IID_IStream_ = {0x0c, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const wguid IID_ISeqStream = {0x0c733a30, 0x2a1c, 0x11ce, {0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3a}};
static const wguid IID_IWICStream = {0x135ff860, 0x22b7, 0x4ddf, {0xb0, 0xf6, 0x21, 0x8f, 0x4f, 0x29, 0x9a, 0x43}};
static const wguid IID_IComponentInfo = {0x23bc3f0a, 0x698b, 0x4357, {0x88, 0x6b, 0xf2, 0x4d, 0x50, 0x67, 0x13, 0x34}};
static const wguid IID_ICodecInfo = {0xe87a44c4, 0xb76e, 0x4c47, {0x8b, 0x09, 0x29, 0x8e, 0xb1, 0x2a, 0x27, 0x14}};
static const wguid IID_IDecoderInfo = {0xd8cd007f, 0xd08f, 0x4191, {0x9b, 0xfc, 0x23, 0x6e, 0xa7, 0xf0, 0xe4, 0xb5}};
static const wguid IID_IPixelFormatInfo = {0xe8eda601, 0x3d48, 0x431a, {0xab, 0x44, 0x69, 0x05, 0x9b, 0xe8, 0x8b, 0xbe}};
static const wguid GUID_VendorMicrosoft_ = {0xf0e749ca, 0xedef, 0x4589, {0xa7, 0x3a, 0xee, 0x0e, 0x62, 0x6a, 0x2a, 0x2b}};

/* ---------------------------------------------------------------- pixel formats */
enum { F_DC, F_I1, F_I2, F_I4, F_I8, F_BW, F_G2, F_G4, F_G8, F_555, F_565, F_G16, F_BGR24, F_RGB24, F_BGR32, F_BGRA,
       F_PBGRA, F_GF32, F_BGR101010, F_RGB48, F_RGBA64, F_PRGBA64, F_RGBA128F, F_PRGBA128F, F_RGB128F, F_CMYK,
       F_RGBA, F_PRGBA, F_RGB32, F_A8, F_N };
#define PF(n) {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, n}}
/* GUID_WICPixelFormat*: bits per pixel and channel count are what IWICPixelFormatInfo reports; WPF's PixelFormat
   asks for them for every format it meets */
static const struct { wguid g; uint8_t bpp, ch; const char *name; } fmts[F_N] = {
    [F_DC] = {PF(0x00), 0, 0, "DontCare"}, [F_I1] = {PF(0x01), 1, 1, "1bppIndexed"}, [F_I2] = {PF(0x02), 2, 1, "2bppIndexed"},
    [F_I4] = {PF(0x03), 4, 1, "4bppIndexed"}, [F_I8] = {PF(0x04), 8, 1, "8bppIndexed"}, [F_BW] = {PF(0x05), 1, 1, "BlackWhite"},
    [F_G2] = {PF(0x06), 2, 1, "2bppGray"}, [F_G4] = {PF(0x07), 4, 1, "4bppGray"}, [F_G8] = {PF(0x08), 8, 1, "8bppGray"},
    [F_555] = {PF(0x09), 16, 3, "16bppBGR555"}, [F_565] = {PF(0x0a), 16, 3, "16bppBGR565"}, [F_G16] = {PF(0x0b), 16, 1, "16bppGray"},
    [F_BGR24] = {PF(0x0c), 24, 3, "24bppBGR"}, [F_RGB24] = {PF(0x0d), 24, 3, "24bppRGB"}, [F_BGR32] = {PF(0x0e), 32, 3, "32bppBGR"},
    [F_BGRA] = {PF(0x0f), 32, 4, "32bppBGRA"}, [F_PBGRA] = {PF(0x10), 32, 4, "32bppPBGRA"}, [F_GF32] = {PF(0x11), 32, 1, "32bppGrayFloat"},
    [F_BGR101010] = {PF(0x14), 32, 3, "32bppBGR101010"}, [F_RGB48] = {PF(0x15), 48, 3, "48bppRGB"}, [F_RGBA64] = {PF(0x16), 64, 4, "64bppRGBA"},
    [F_PRGBA64] = {PF(0x17), 64, 4, "64bppPRGBA"}, [F_RGBA128F] = {PF(0x19), 128, 4, "128bppRGBAFloat"},
    [F_PRGBA128F] = {PF(0x1a), 128, 4, "128bppPRGBAFloat"}, [F_RGB128F] = {PF(0x1b), 128, 3, "128bppRGBFloat"},
    [F_CMYK] = {PF(0x1c), 32, 4, "32bppCMYK"},
    [F_RGBA] = {{0xf5c7ad2d, 0x6a8d, 0x43dd, {0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9}}, 32, 4, "32bppRGBA"},
    [F_PRGBA] = {{0x3cc4a650, 0xa527, 0x4d37, {0xa9, 0x16, 0x31, 0x42, 0xc7, 0xeb, 0xed, 0xba}}, 32, 4, "32bppPRGBA"},
    [F_RGB32] = {{0xd98c6b95, 0x3efe, 0x47d6, {0xbb, 0x25, 0xeb, 0x17, 0x48, 0xab, 0x0c, 0xf1}}, 32, 3, "32bppRGB"},
    [F_A8] = {{0xe6cd0116, 0xeeba, 0x4161, {0xaa, 0x85, 0x27, 0xdd, 0x9f, 0xb3, 0xa8, 0x95}}, 8, 1, "8bppAlpha"},
};
static int fmt_of(const wguid *g) { for (int i = 0; i < F_N; i++) if (geq(g, &fmts[i].g)) return i; return -1; }
static uint32_t rowbytes(int f, uint32_t w) { return (uint32_t)(((uint64_t)w * fmts[f].bpp + 7) / 8); }
static int indexed(int f) { return f >= F_I1 && f <= F_I8; }

static uint8_t premul(uint8_t c, uint8_t a) { return (uint8_t)((c * a + 127) / 255); }
static uint8_t unpremul(uint8_t c, uint8_t a) { if (!a) return 0; uint32_t v = (c * 255u + a / 2) / a; return v > 255 ? 255 : (uint8_t)v; }
static void put(uint8_t *d, uint8_t b, uint8_t g, uint8_t r, uint8_t a) { d[0] = b; d[1] = g; d[2] = r; d[3] = a; }
static void put_argb(uint8_t *d, uint32_t c) { put(d, c & 255, c >> 8 & 255, c >> 16 & 255, c >> 24); }
static int can_to(int f) { return f == F_I1 || f == F_I2 || f == F_I4 || f == F_I8 || f == F_BW || f == F_G2 || f == F_G4 || f == F_G8 ||
    f == F_555 || f == F_565 || f == F_G16 || f == F_BGR24 || f == F_RGB24 || f == F_BGR32 || f == F_BGRA || f == F_PBGRA ||
    f == F_RGBA || f == F_PRGBA || f == F_RGB32 || f == F_A8 || f == F_RGB48 || f == F_RGBA64 || f == F_PRGBA64; }
static int can_from(int f) { return f == F_BGR24 || f == F_RGB24 || f == F_BGR32 || f == F_BGRA || f == F_PBGRA || f == F_RGBA ||
    f == F_PRGBA || f == F_RGB32 || f == F_G8 || f == F_A8 || f == F_555 || f == F_565; }

/* n pixels of format f (a row starting at bit 0) -> BGRA, not premultiplied */
static void to_bgra(int f, const uint8_t *s, uint32_t n, uint8_t *d, const uint32_t *pal, uint32_t npal) {
    for (uint32_t i = 0; i < n; i++, d += 4) {
        const uint8_t *p; uint32_t v;
        switch (f) {
        case F_I1: case F_I2: case F_I4: case F_I8: case F_BW: case F_G2: case F_G4: {
            uint32_t b = fmts[f].bpp, bit = i * b; v = s[bit / 8] >> (8 - b - bit % 8) & ((1u << b) - 1);   /* first pixel in the high bits */
            if (f == F_BW || f == F_G2 || f == F_G4) { uint8_t g = (uint8_t)(v * 255 / ((1u << b) - 1)); put(d, g, g, g, 255); }
            else put_argb(d, v < npal ? pal[v] : 0xff000000);
            break; }
        case F_G8: put(d, s[i], s[i], s[i], 255); break;
        case F_G16: put(d, s[2 * i + 1], s[2 * i + 1], s[2 * i + 1], 255); break;   /* little-endian: the high byte */
        case F_555: v = s[2 * i] | s[2 * i + 1] << 8; put(d, (v & 31) * 255 / 31, (v >> 5 & 31) * 255 / 31, (v >> 10 & 31) * 255 / 31, 255); break;
        case F_565: v = s[2 * i] | s[2 * i + 1] << 8; put(d, (v & 31) * 255 / 31, (v >> 5 & 63) * 255 / 63, (v >> 11 & 31) * 255 / 31, 255); break;
        case F_BGR24: p = s + 3 * i; put(d, p[0], p[1], p[2], 255); break;
        case F_RGB24: p = s + 3 * i; put(d, p[2], p[1], p[0], 255); break;
        case F_BGR32: p = s + 4 * i; put(d, p[0], p[1], p[2], 255); break;
        case F_BGRA: p = s + 4 * i; put(d, p[0], p[1], p[2], p[3]); break;
        case F_PBGRA: p = s + 4 * i; put(d, unpremul(p[0], p[3]), unpremul(p[1], p[3]), unpremul(p[2], p[3]), p[3]); break;
        case F_RGBA: p = s + 4 * i; put(d, p[2], p[1], p[0], p[3]); break;
        case F_PRGBA: p = s + 4 * i; put(d, unpremul(p[2], p[3]), unpremul(p[1], p[3]), unpremul(p[0], p[3]), p[3]); break;
        case F_RGB32: p = s + 4 * i; put(d, p[2], p[1], p[0], 255); break;
        case F_A8: put(d, 0, 0, 0, s[i]); break;
        case F_RGB48: p = s + 6 * i; put(d, p[5], p[3], p[1], 255); break;
        case F_RGBA64: p = s + 8 * i; put(d, p[5], p[3], p[1], p[7]); break;
        case F_PRGBA64: p = s + 8 * i; put(d, unpremul(p[5], p[7]), unpremul(p[3], p[7]), unpremul(p[1], p[7]), p[7]); break;
        default: put(d, 0, 0, 0, 0);
        }
    }
}
/* BGRA (not premultiplied) -> n pixels of format f */
static void from_bgra(int f, const uint8_t *s, uint32_t n, uint8_t *d) {
    for (uint32_t i = 0; i < n; i++, s += 4) {
        uint8_t b = s[0], g = s[1], r = s[2], a = s[3]; uint8_t *p; uint32_t v;
        switch (f) {
        case F_BGR24: p = d + 3 * i; p[0] = b; p[1] = g; p[2] = r; break;
        case F_RGB24: p = d + 3 * i; p[0] = r; p[1] = g; p[2] = b; break;
        case F_BGR32: put(d + 4 * i, b, g, r, 255); break;
        case F_BGRA: put(d + 4 * i, b, g, r, a); break;
        case F_PBGRA: put(d + 4 * i, premul(b, a), premul(g, a), premul(r, a), a); break;
        case F_RGBA: put(d + 4 * i, r, g, b, a); break;
        case F_PRGBA: put(d + 4 * i, premul(r, a), premul(g, a), premul(b, a), a); break;
        case F_RGB32: put(d + 4 * i, r, g, b, 255); break;
        case F_G8: d[i] = (uint8_t)((r * 299 + g * 587 + b * 114 + 500) / 1000); break;   /* Rec. 601 luma */
        case F_A8: d[i] = a; break;
        case F_565: v = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3; d[2 * i] = v & 255; d[2 * i + 1] = v >> 8; break;
        case F_555: v = (r >> 3) << 10 | (g >> 3) << 5 | b >> 3; d[2 * i] = v & 255; d[2 * i + 1] = v >> 8; break;
        }
    }
}

/* ---------------------------------------------------------------- objects */
enum { K_FAC = 0x57494301, K_STM, K_DEC, K_SRC, K_LOCK, K_PAL, K_INFO };
enum { S_BMP, S_FRAME, S_CONV, S_SCALE, S_CLIP, S_FLIP };
typedef struct { void **vt; int32_t ref; uint32_t kind; } wobj;
typedef struct { void **vt; int32_t ref; uint32_t kind; int type; uint32_t n; uint32_t c[256]; } wpal;
/* every bitmap source: a bitmap or decoded frame owns pixels; the others pull from `in` */
typedef struct wsrc { void **vt; int32_t ref; uint32_t kind; int sk, fmt, ready; uint32_t w, h; double dx, dy;
    uint8_t *px; uint32_t stride; int32_t locks;           /* pixels (bitmap, frame, and the cache of scaler/rotator) */
    uint32_t pal[256], npal; int paltype;                   /* palette of an indexed source */
    void *in; int infmt; wrect r; int opt; void *keep; } wsrc;   /* keep: the decoder behind a frame */
typedef struct { void **vt; int32_t ref; uint32_t kind; wsrc *b; wrect r; int write; } wlock;
typedef struct { void **vt; int32_t ref; uint32_t kind; uint8_t *mem; uint64_t size, pos; void *in; CFDataRef own; } wstm;
typedef struct { void **vt; int32_t ref; uint32_t kind; CFDataRef data; CGImageSourceRef is; int codec; uint32_t frames; } wdec;
typedef struct { void **vt; int32_t ref; uint32_t kind; int codec, fmt; } winfo;   /* codec >= 0: a decoder; else fmt */

static int32_t ref_add(void *o) { return __atomic_add_fetch(&((wobj *)o)->ref, 1, __ATOMIC_SEQ_CST); }
static void *mk(size_t n, void **vt, uint32_t kind) { wobj *o = calloc(1, n); if (o) { o->vt = vt; o->ref = 1; o->kind = kind; } return o; }
static void com_release(void *o) { if (o) GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))VT(o, 2)), 1, o); }
static void com_addref(void *o) { if (o) GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))VT(o, 1)), 1, o); }

/* QueryInterface over a list of the ids an object answers to */
static HR qi(void *t, const wguid *iid, void **out, const wguid *const *ids) {
    if (!out) return E_POINTER_;
    *out = 0;
    if (geq(iid, &IID_IUnknown_)) { ref_add(t); *out = t; return S_OK_; }
    for (; *ids; ids++) if (geq(iid, *ids)) { ref_add(t); *out = t; return S_OK_; }
    return E_NOINTERFACE_;
}
static WINAPI64 uint32_t m_addref(void *t) { return (uint32_t)ref_add(t); }
static WINAPI64 HR m_notimpl(void *t) { return E_NOTIMPL_; }   /* a slot this layer has no function for */
static WINAPI64 HR m_unsupported(void *t) { return WE_UNSUPPORTEDOPERATION; }
static WINAPI64 HR m_nothumb(void *t) { return WE_CODECNOTHUMBNAIL; }

/* ---------------------------------------------------------------- codecs */
#define CF(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) {a, b, c, {d0, d1, d2, d3, d4, d5, d6, d7}}
static const struct { const char *uti, *name, *mime, *ext; wguid container, clsid; int multi, anim, lossless; } codecs[] = {
    {"public.png", "PNG Decoder", "image/png", ".png", CF(0x1b7cfaf4, 0x713f, 0x473c, 0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf),
     CF(0x389ea17b, 0x5078, 0x4cde, 0xb6, 0xef, 0x25, 0xc1, 0x51, 0x75, 0xc7, 0x51), 0, 0, 1},
    {"public.jpeg", "JPEG Decoder", "image/jpeg", ".jpeg,.jpe,.jpg,.jfif,.exif", CF(0x19e4a5aa, 0x5662, 0x4fc5, 0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57),
     CF(0x9456a480, 0xe88b, 0x43ea, 0x9e, 0x73, 0x0b, 0x2d, 0x9b, 0x71, 0xb1, 0xca), 0, 0, 0},
    {"com.compuserve.gif", "GIF Decoder", "image/gif", ".gif", CF(0x1f8a5601, 0x7d4d, 0x4cbd, 0x9c, 0x82, 0x1b, 0xc8, 0xd4, 0xee, 0xb9, 0xa5),
     CF(0x381dda3c, 0x9ce9, 0x4834, 0xa2, 0x3e, 0x1f, 0x98, 0xf8, 0xfc, 0x52, 0xbe), 1, 1, 1},
    {"com.microsoft.bmp", "BMP Decoder", "image/bmp", ".bmp,.dib,.rle", CF(0x0af1d87e, 0xfcfe, 0x4188, 0xbd, 0xeb, 0xa7, 0x90, 0x64, 0x71, 0xcb, 0xe3),
     CF(0x6b462062, 0x7cbf, 0x400d, 0x9f, 0xdb, 0x81, 0x3d, 0xd1, 0x0f, 0x27, 0x78), 0, 0, 1},
    {"public.tiff", "TIFF Decoder", "image/tiff", ".tiff,.tif", CF(0x163bcc30, 0xe2e9, 0x4f0b, 0x96, 0x1d, 0xa3, 0xe9, 0xfd, 0xb7, 0x88, 0xa3),
     CF(0xb54e85d9, 0xfe23, 0x499f, 0x8b, 0x88, 0x6a, 0xce, 0xa7, 0x13, 0x75, 0x2b), 1, 0, 1},
    {"com.microsoft.ico", "ICO Decoder", "image/ico,image/x-icon", ".ico,.icon", CF(0xa3a860c4, 0x338f, 0x4c17, 0x91, 0x9a, 0xfb, 0xa4, 0xb5, 0x62, 0x8f, 0x21),
     CF(0xc61bfcdf, 0x2e0f, 0x4aad, 0xa8, 0xd7, 0xe0, 0x6b, 0xaf, 0xeb, 0xcd, 0xfe), 1, 0, 1},
    {"org.webmproject.webp", "WebP Decoder", "image/webp", ".webp", CF(0xe094b0e2, 0x67f2, 0x45b3, 0xb0, 0xea, 0x11, 0x53, 0x37, 0xca, 0x7c, 0xf3),
     CF(0x7693e886, 0x51c9, 0x4070, 0x84, 0x19, 0x9f, 0x70, 0x73, 0x8e, 0xc8, 0xfa), 0, 0, 0},
    {"public.heic", "HEIF Decoder", "image/heic", ".heic,.heif", CF(0xe1e62521, 0x6787, 0x405b, 0xa3, 0x39, 0x50, 0x07, 0x15, 0xb5, 0x76, 0x3f),
     CF(0xe9a4a80a, 0x44fe, 0x4de4, 0x89, 0x71, 0x71, 0x50, 0xb1, 0x0a, 0x51, 0x99), 0, 0, 0},
};
enum { NCODEC = sizeof codecs / sizeof *codecs };
static int codec_of_uti(CFStringRef t) {
    if (!t) return -1;
    char b[128]; if (!CFStringGetCString(t, b, sizeof b, kCFStringEncodingUTF8)) return -1;
    if (!strcmp(b, "com.microsoft.cur")) return 5;   /* a cursor is the ICO container on Windows */
    for (int i = 0; i < NCODEC; i++) if (!strcmp(b, codecs[i].uti)) return i;
    return -1;
}

/* ---------------------------------------------------------------- palettes */
static WINAPI64 HR pal_qi(void *t, const wguid *iid, void **o) { static const wguid *const ids[] = {&IID_IPalette, 0}; return qi(t, iid, o, ids); }
static WINAPI64 uint32_t pal_release(wpal *t) { int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST); if (!r) { t->kind = 0; free(t); } return (uint32_t)r; }
/* WICBitmapPaletteType: Custom 0, FixedBW 2, FixedGray4 10, FixedGray16 11, FixedGray256 12. The halftone and web
   palettes are not built yet: they fail with E_NOTIMPL rather than hand back a wrong table */
static WINAPI64 HR pal_predef(wpal *t, int type, int transparent) {
    int n = type == 2 ? 2 : type == 10 ? 4 : type == 11 ? 16 : type == 12 ? 256 : 0;
    if (!n) return type == 0 || type == 1 ? E_INVALIDARG_ : E_NOTIMPL_;
    for (int i = 0; i < n; i++) { uint32_t g = (uint32_t)(i * 255 / (n - 1)); t->c[i] = 0xff000000u | g << 16 | g << 8 | g; }
    t->n = (uint32_t)n; t->type = type;
    if (transparent && n < 256) t->c[t->n++] = 0;
    return S_OK_;
}
static WINAPI64 HR pal_custom(wpal *t, const uint32_t *c, uint32_t n) {
    if (n > 256 || (n && !c)) return E_INVALIDARG_;
    memcpy(t->c, c, n * 4); t->n = n; t->type = 0; return S_OK_;
}
static WINAPI64 HR pal_from_palette(wpal *t, void *src) {
    if (!src) return E_INVALIDARG_;
    uint32_t n = 0, got = 0; int type = 0;
    HR hr = GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t *))VT(src, 8)), 2, src, &n); if (hr) return hr;
    if (n > 256) return E_INVALIDARG_;
    hr = GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t, uint32_t *, uint32_t *))VT(src, 9)), 4, src, n, t->c, &got); if (hr) return hr;
    GCALL(HR, ((WINAPI64 HR (*)(void *, int *))VT(src, 7)), 2, src, &type);
    t->n = got; t->type = type; return S_OK_;
}
static WINAPI64 HR pal_type(wpal *t, int *o) { if (!o) return E_INVALIDARG_; *o = t->type; return S_OK_; }
static WINAPI64 HR pal_count(wpal *t, uint32_t *o) { if (!o) return E_INVALIDARG_; *o = t->n; return S_OK_; }
static WINAPI64 HR pal_colors(wpal *t, uint32_t cap, uint32_t *c, uint32_t *got) {
    if (!c || !got) return E_INVALIDARG_;
    uint32_t n = cap < t->n ? cap : t->n; memcpy(c, t->c, n * 4); *got = n; return S_OK_;
}
static WINAPI64 HR pal_isbw(wpal *t, int *o) { if (!o) return E_INVALIDARG_; *o = t->type == 2; return S_OK_; }
static WINAPI64 HR pal_isgray(wpal *t, int *o) {
    if (!o) return E_INVALIDARG_;
    int g = 1; for (uint32_t i = 0; i < t->n; i++) { uint32_t c = t->c[i]; if ((c & 255) != (c >> 8 & 255) || (c & 255) != (c >> 16 & 255)) g = 0; }
    *o = g; return S_OK_;
}
static WINAPI64 HR pal_hasalpha(wpal *t, int *o) { if (!o) return E_INVALIDARG_; int a = 0; for (uint32_t i = 0; i < t->n; i++) a |= t->c[i] >> 24 != 255; *o = a; return S_OK_; }
static void *pal_vt[] = {pal_qi, m_addref, pal_release, pal_predef, pal_custom, m_notimpl /* InitializeFromBitmap: median cut, not built */,
    pal_from_palette, pal_type, pal_count, pal_colors, pal_isbw, pal_isgray, pal_hasalpha};
static wpal *pal_new(void) { return mk(sizeof(wpal), pal_vt, K_PAL); }

/* ---------------------------------------------------------------- bitmap sources */
static void **src_vt[6];
static const wguid *const ids_bmp[] = {&IID_ISource, &IID_IBitmap, 0}, *const ids_frame[] = {&IID_ISource, &IID_IFrame, 0},
    *const ids_conv[] = {&IID_ISource, &IID_IConverter, 0}, *const ids_scale[] = {&IID_ISource, &IID_IScaler, 0},
    *const ids_clip[] = {&IID_ISource, &IID_IClipper, 0}, *const ids_flip[] = {&IID_ISource, &IID_IFlip, 0};
static const wguid *const *const src_ids[6] = {ids_bmp, ids_frame, ids_conv, ids_scale, ids_clip, ids_flip};
static WINAPI64 HR src_qi(wsrc *t, const wguid *iid, void **o) { return qi(t, iid, o, src_ids[t->sk]); }
static WINAPI64 uint32_t src_release(wsrc *t) {
    int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST);
    if (!r) { com_release(t->in); com_release(t->keep); free(t->px); t->kind = 0; free(t); }
    return (uint32_t)r;
}
static wsrc *src_new(int sk) { wsrc *s = mk(sizeof(wsrc), src_vt[sk], K_SRC); if (s) { s->sk = sk; s->dx = s->dy = 96; } return s; }
static HR alloc_px(wsrc *s, int fmt, uint32_t w, uint32_t h) {
    s->fmt = fmt; s->w = w; s->h = h; s->stride = (rowbytes(fmt, w) + 3) & ~3u;   /* DIB-style 4-byte rows */
    if (!w || !h) return E_INVALIDARG_;
    if ((uint64_t)s->stride * h > 0x7fffffff) return E_OUTOFMEMORY_;
    s->px = calloc(1, (size_t)s->stride * h); return s->px ? S_OK_ : E_OUTOFMEMORY_;
}

/* foreign-safe calls into any IWICBitmapSource */
static HR s_size(void *s, uint32_t *w, uint32_t *h) { return GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t *, uint32_t *))VT(s, 3)), 3, s, w, h); }
static HR s_fmt(void *s, int *f) {
    wguid g; HR hr = GCALL(HR, ((WINAPI64 HR (*)(void *, wguid *))VT(s, 4)), 2, s, &g); if (hr) return hr;
    *f = fmt_of(&g); return *f < 0 ? WE_UNSUPPORTEDPIXELFORMAT : S_OK_;
}
static HR s_res(void *s, double *x, double *y) { return GCALL(HR, ((WINAPI64 HR (*)(void *, double *, double *))VT(s, 5)), 3, s, x, y); }
static HR s_copy(void *s, const wrect *r, uint32_t stride, uint32_t size, uint8_t *b) {
    return GCALL(HR, ((WINAPI64 HR (*)(void *, const wrect *, uint32_t, uint32_t, uint8_t *))VT(s, 7)), 5, s, r, stride, size, b);
}
/* the colours of an indexed source, through a palette object it fills */
static HR s_palette(void *s, uint32_t *c, uint32_t *n) {
    wpal *p = pal_new(); if (!p) return E_OUTOFMEMORY_;
    HR hr = GCALL(HR, ((WINAPI64 HR (*)(void *, void *))VT(s, 6)), 2, s, p);
    if (!hr) { memcpy(c, p->c, p->n * 4); *n = p->n; }
    pal_release(p); return hr;
}
/* the whole of a source, in its own format, rows `stride` apart */
static HR s_pull_all(void *s, int fmt, uint32_t w, uint32_t h, uint8_t **out, uint32_t *stride) {
    *stride = (rowbytes(fmt, w) + 3) & ~3u; *out = malloc((size_t)*stride * h);
    if (!*out) return E_OUTOFMEMORY_;
    wrect r = {0, 0, (int32_t)w, (int32_t)h}; HR hr = s_copy(s, &r, *stride, *stride * h, *out);
    if (hr) { free(*out); *out = 0; }
    return hr;
}

static WINAPI64 HR src_size(wsrc *t, uint32_t *w, uint32_t *h) {
    if (!w || !h) return E_INVALIDARG_;
    if (!t->ready) return WE_NOTINITIALIZED;
    *w = t->w; *h = t->h; return S_OK_;
}
static WINAPI64 HR src_format(wsrc *t, wguid *g) { if (!g) return E_INVALIDARG_; if (!t->ready) return WE_NOTINITIALIZED; *g = fmts[t->fmt].g; return S_OK_; }
static WINAPI64 HR src_res(wsrc *t, double *x, double *y) {
    if (!x || !y) return E_INVALIDARG_;
    if (!t->ready) return WE_NOTINITIALIZED;
    *x = t->dx; *y = t->dy; return S_OK_;
}
static WINAPI64 HR src_copypal(wsrc *t, void *pal) {
    if (!pal) return E_INVALIDARG_;
    if (!t->ready) return WE_NOTINITIALIZED;
    if (!indexed(t->fmt) || !t->npal) return WE_PALETTEUNAVAILABLE;
    return GCALL(HR, ((WINAPI64 HR (*)(void *, const uint32_t *, uint32_t))VT(pal, 4)), 3, pal, t->pal, t->npal);
}
/* the checks every CopyPixels makes before touching the buffer: WPF relies on the refusals to size its buffers */
static HR copy_args(wsrc *t, const wrect *rc, uint32_t stride, uint32_t size, const uint8_t *b, wrect *r) {
    if (!t->ready) return WE_NOTINITIALIZED;
    *r = rc ? *rc : (wrect){0, 0, (int32_t)t->w, (int32_t)t->h};
    if (r->x < 0 || r->y < 0 || r->w < 0 || r->h < 0 || (uint32_t)r->x + (uint32_t)r->w > t->w || (uint32_t)r->y + (uint32_t)r->h > t->h) return E_INVALIDARG_;
    if (!r->w || !r->h) return S_OK_;
    if (!b) return E_INVALIDARG_;
    uint32_t rb = rowbytes(t->fmt, (uint32_t)r->w);
    if (stride < rb) return E_INVALIDARG_;
    if ((uint64_t)stride * (uint32_t)(r->h - 1) + rb > size) return WE_INSUFFICIENTBUFFER;
    return S_FALSE_;   /* go on */
}
/* rows out of a pixel store; a sub-byte format whose rectangle starts mid-byte is shifted to bit 0, as WIC does */
static void copy_rows(const uint8_t *px, uint32_t pstride, int fmt, const wrect *r, uint32_t stride, uint8_t *b) {
    uint32_t bpp = fmts[fmt].bpp, rb = rowbytes(fmt, (uint32_t)r->w);
    for (int32_t y = 0; y < r->h; y++) {
        const uint8_t *s = px + (size_t)(r->y + y) * pstride; uint8_t *d = b + (size_t)y * stride;
        uint64_t bit = (uint64_t)r->x * bpp;
        if (bit % 8 == 0) { memcpy(d, s + bit / 8, rb); continue; }
        memset(d, 0, rb);
        for (uint64_t k = 0; k < (uint64_t)r->w * bpp; k++) {
            uint64_t sb = bit + k; if (s[sb / 8] >> (7 - sb % 8) & 1) d[k / 8] |= (uint8_t)(0x80 >> k % 8);
        }
    }
}

/* the pixels of a scaler or rotator are made once, at the first read */
static HR make_cache(wsrc *t);
static WINAPI64 HR src_copy(wsrc *t, const wrect *rc, uint32_t stride, uint32_t size, uint8_t *b) {
    wrect r; HR hr = copy_args(t, rc, stride, size, b, &r); if (hr != S_FALSE_) return hr;
    switch (t->sk) {
    case S_BMP: case S_FRAME: copy_rows(t->px, t->stride, t->fmt, &r, stride, b); return S_OK_;
    case S_SCALE: case S_FLIP:
        if (!t->px && (hr = make_cache(t))) return hr;
        copy_rows(t->px, t->stride, t->fmt, &r, stride, b); return S_OK_;
    case S_CLIP: { wrect q = {r.x + t->r.x, r.y + t->r.y, r.w, r.h}; return s_copy(t->in, &q, stride, size, b); }
    case S_CONV: {
        if (t->infmt == t->fmt) return s_copy(t->in, &r, stride, size, b);
        uint32_t irb = rowbytes(t->infmt, (uint32_t)r.w); uint8_t *tmp = malloc((size_t)irb * r.h), *row = malloc((size_t)r.w * 4);
        if (!tmp || !row) { free(tmp); free(row); return E_OUTOFMEMORY_; }
        hr = s_copy(t->in, &r, irb, irb * (uint32_t)r.h, tmp);
        for (int32_t y = 0; !hr && y < r.h; y++) {
            to_bgra(t->infmt, tmp + (size_t)y * irb, (uint32_t)r.w, row, t->pal, t->npal);
            from_bgra(t->fmt, row, (uint32_t)r.w, b + (size_t)y * stride);
        }
        free(tmp); free(row); return hr;
    }
    }
    return E_FAIL_;
}

/* IWICBitmap */
static WINAPI64 HR bmp_setpal(wsrc *t, void *pal) {
    if (!pal) return E_INVALIDARG_;
    if (!indexed(t->fmt)) return WE_UNSUPPORTEDOPERATION;
    uint32_t n = 0; HR hr = GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t *))VT(pal, 8)), 2, pal, &n); if (hr) return hr;
    if (n > 256) return E_INVALIDARG_;
    return GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t, uint32_t *, uint32_t *))VT(pal, 9)), 4, pal, n, t->pal, &t->npal);
}
static WINAPI64 HR bmp_setres(wsrc *t, double x, double y) { if (x <= 0 || y <= 0) return E_INVALIDARG_; t->dx = x; t->dy = y; return S_OK_; }
static WINAPI64 HR lock_qi(void *t, const wguid *iid, void **o) { static const wguid *const ids[] = {&IID_ILock, 0}; return qi(t, iid, o, ids); }
static WINAPI64 uint32_t lock_release(wlock *t) {
    int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST);
    if (!r) { __atomic_sub_fetch(&t->b->locks, t->write ? 0x10000 : 1, __ATOMIC_SEQ_CST); src_release(t->b); t->kind = 0; free(t); }
    return (uint32_t)r;
}
static WINAPI64 HR lock_size(wlock *t, uint32_t *w, uint32_t *h) { if (!w || !h) return E_INVALIDARG_; *w = (uint32_t)t->r.w; *h = (uint32_t)t->r.h; return S_OK_; }
static WINAPI64 HR lock_stride(wlock *t, uint32_t *s) { if (!s) return E_INVALIDARG_; *s = t->b->stride; return S_OK_; }
static WINAPI64 HR lock_data(wlock *t, uint32_t *n, uint8_t **p) {
    if (!n || !p) return E_INVALIDARG_;
    wsrc *b = t->b; *p = b->px + (size_t)t->r.y * b->stride + (size_t)t->r.x * fmts[b->fmt].bpp / 8;
    *n = b->stride * (uint32_t)(t->r.h - 1) + rowbytes(b->fmt, (uint32_t)t->r.w); return S_OK_;
}
static WINAPI64 HR lock_format(wlock *t, wguid *g) { if (!g) return E_INVALIDARG_; *g = fmts[t->b->fmt].g; return S_OK_; }
static void *lock_vt[] = {lock_qi, m_addref, lock_release, lock_size, lock_stride, lock_data, lock_format};
/* WICBitmapLockRead 1, WICBitmapLockWrite 2: any number of readers, or one writer. `locks` counts readers in the low
   16 bits and writers above them */
static WINAPI64 HR bmp_lock(wsrc *t, const wrect *rc, uint32_t flags, wlock **o) {
    if (!o) return E_INVALIDARG_;
    *o = 0;
    wrect r = rc ? *rc : (wrect){0, 0, (int32_t)t->w, (int32_t)t->h};
    if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0 || (uint32_t)r.x + (uint32_t)r.w > t->w || (uint32_t)r.y + (uint32_t)r.h > t->h) return E_INVALIDARG_;
    if (((uint64_t)r.x * fmts[t->fmt].bpp) % 8) return WE_UNSUPPORTEDOPERATION;   /* a lock must start on a byte */
    int w = (flags & 2) != 0;
    for (;;) {
        int32_t cur = __atomic_load_n(&t->locks, __ATOMIC_SEQ_CST);
        if (cur >= 0x10000 || (w && cur)) return WE_ALREADYLOCKED;
        if (__atomic_compare_exchange_n(&t->locks, &cur, cur + (w ? 0x10000 : 1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) break;
    }
    wlock *l = mk(sizeof(wlock), lock_vt, K_LOCK);
    if (!l) { __atomic_sub_fetch(&t->locks, w ? 0x10000 : 1, __ATOMIC_SEQ_CST); return E_OUTOFMEMORY_; }
    l->b = t; l->r = r; l->write = w; ref_add(t); *o = l; return S_OK_;
}

/* IWICBitmapFrameDecode: no metadata reader, no colour contexts, no thumbnail yet */
static WINAPI64 HR frame_ctx(wsrc *t, uint32_t n, void **c, uint32_t *got) { if (!got) return E_INVALIDARG_; *got = 0; return S_OK_; }

/* IWICFormatConverter::Initialize(source, dstFormat, dither, palette, alphaThresholdPercent, paletteTranslate) */
static WINAPI64 HR conv_init(wsrc *t, void *in, const wguid *dst, int dither, void *pal, double alpha, int translate) {
    if (!in || !dst) return E_INVALIDARG_;
    if (t->ready) return WE_WRONGSTATE;
    int df = fmt_of(dst), sf; HR hr = s_fmt(in, &sf); if (hr) return hr;
    if (df < 0) return WE_UNSUPPORTEDPIXELFORMAT;
    if (df != sf && (!can_to(sf) || !can_from(df))) return WE_UNSUPPORTEDPIXELFORMAT;   /* indexed targets need a palette search: later */
    if ((hr = s_size(in, &t->w, &t->h)) || (hr = s_res(in, &t->dx, &t->dy))) return hr;
    if (indexed(sf) && df != sf && (hr = s_palette(in, t->pal, &t->npal))) return hr;
    com_addref(in); t->in = in; t->infmt = sf; t->fmt = df; t->ready = 1; return S_OK_;
}
static WINAPI64 HR conv_can(wsrc *t, const wguid *s, const wguid *d, int *o) {
    if (!o) return E_INVALIDARG_;
    int sf = fmt_of(s), df = fmt_of(d); *o = sf >= 0 && df >= 0 && (sf == df || (can_to(sf) && can_from(df))); return S_OK_;
}
/* IWICBitmapScaler::Initialize(source, width, height, mode): NearestNeighbor 0, Linear 1, Cubic 2, Fant 3, HQ cubic 4 */
static WINAPI64 HR scale_init(wsrc *t, void *in, uint32_t w, uint32_t h, int mode) {
    if (!in || !w || !h) return E_INVALIDARG_;
    if (t->ready) return WE_WRONGSTATE;
    HR hr; if ((hr = s_fmt(in, &t->infmt)) || (hr = s_size(in, (uint32_t *)&t->r.w, (uint32_t *)&t->r.h)) || (hr = s_res(in, &t->dx, &t->dy))) return hr;
    /* nearest neighbour copies whole pixels in any byte-sized format; filtering goes through premultiplied BGRA,
       and the result is handed back in the source's format when it can be written, else in 32bppPBGRA */
    t->fmt = mode == 0 && fmts[t->infmt].bpp % 8 == 0 ? t->infmt : can_to(t->infmt) && can_from(t->infmt) ? t->infmt : F_PBGRA;
    if (mode != 0 && !can_to(t->infmt)) return WE_UNSUPPORTEDPIXELFORMAT;
    com_addref(in); t->in = in; t->w = w; t->h = h; t->opt = mode; t->ready = 1; return S_OK_;
}
static WINAPI64 HR clip_init(wsrc *t, void *in, const wrect *r) {
    if (!in || !r) return E_INVALIDARG_;
    if (t->ready) return WE_WRONGSTATE;
    uint32_t w, h; HR hr; if ((hr = s_size(in, &w, &h)) || (hr = s_fmt(in, &t->fmt)) || (hr = s_res(in, &t->dx, &t->dy))) return hr;
    if (r->x < 0 || r->y < 0 || r->w <= 0 || r->h <= 0 || (uint32_t)r->x + (uint32_t)r->w > w || (uint32_t)r->y + (uint32_t)r->h > h) return E_INVALIDARG_;
    if (indexed(t->fmt)) s_palette(in, t->pal, &t->npal);
    com_addref(in); t->in = in; t->r = *r; t->w = (uint32_t)r->w; t->h = (uint32_t)r->h; t->ready = 1; return S_OK_;
}
/* WICBitmapTransformOptions: Rotate0 0, Rotate90 1, Rotate180 2, Rotate270 3 (clockwise), FlipHorizontal 8, FlipVertical 16 */
static WINAPI64 HR flip_init(wsrc *t, void *in, int opt) {
    if (!in) return E_INVALIDARG_;
    if (t->ready) return WE_WRONGSTATE;
    if (opt & ~0x1b) return E_INVALIDARG_;
    uint32_t w, h; HR hr; if ((hr = s_size(in, &w, &h)) || (hr = s_fmt(in, &t->fmt)) || (hr = s_res(in, &t->dx, &t->dy))) return hr;
    if (fmts[t->fmt].bpp % 8) return WE_UNSUPPORTEDPIXELFORMAT;
    if (indexed(t->fmt)) s_palette(in, t->pal, &t->npal);
    int rot = opt & 3; t->w = rot & 1 ? h : w; t->h = rot & 1 ? w : h; if (rot & 1) { double d = t->dx; t->dx = t->dy; t->dy = d; }
    com_addref(in); t->in = in; t->infmt = t->fmt; t->r = (wrect){0, 0, (int32_t)w, (int32_t)h}; t->opt = opt; t->ready = 1; return S_OK_;
}
static HR make_cache(wsrc *t) {
    uint32_t sw = (uint32_t)t->r.w, sh = (uint32_t)t->r.h, ss; uint8_t *sp; HR hr;
    if ((hr = s_pull_all(t->in, t->infmt, sw, sh, &sp, &ss))) return hr;
    wsrc tmp = {0}; if ((hr = alloc_px(&tmp, t->fmt, t->w, t->h))) { free(sp); return hr; }
    uint32_t B = fmts[t->fmt].bpp / 8;
    if (t->sk == S_FLIP) {
        int rot = t->opt & 3, fh = t->opt & 8, fv = t->opt & 16;
        for (uint32_t y = 0; y < t->h; y++) for (uint32_t x = 0; x < t->w; x++) {
            uint32_t X = fh ? t->w - 1 - x : x, Y = fv ? t->h - 1 - y : y, u, v;   /* flips apply to the rotated image */
            switch (rot) { case 1: u = Y; v = sh - 1 - X; break; case 2: u = sw - 1 - X; v = sh - 1 - Y; break;
                           case 3: u = sw - 1 - Y; v = X; break; default: u = X; v = Y; }
            memcpy(tmp.px + (size_t)y * tmp.stride + x * B, sp + (size_t)v * ss + u * B, B);
        }
    } else if (t->opt == 0) {
        for (uint32_t y = 0; y < t->h; y++) for (uint32_t x = 0; x < t->w; x++) {
            uint32_t u = (uint32_t)(((uint64_t)x * sw * 2 + sw) / (2 * (uint64_t)t->w)), v = (uint32_t)(((uint64_t)y * sh * 2 + sh) / (2 * (uint64_t)t->h));
            memcpy(tmp.px + (size_t)y * tmp.stride + x * B, sp + (size_t)v * ss + u * B, B);   /* the source pixel under the centre */
        }
    } else {
        uint8_t *a = malloc((size_t)sw * sh * 4), *o = malloc((size_t)t->w * t->h * 4);
        uint32_t pal[256], np = 0; if (indexed(t->infmt)) s_palette(t->in, pal, &np);
        if (!a || !o) hr = E_OUTOFMEMORY_;
        for (uint32_t y = 0; !hr && y < sh; y++) {
            to_bgra(t->infmt, sp + (size_t)y * ss, sw, a + (size_t)y * sw * 4, pal, np);
            from_bgra(F_PBGRA, a + (size_t)y * sw * 4, sw, a + (size_t)y * sw * 4);   /* in place: same size per pixel */
        }
        if (!hr) {
            CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB(); uint32_t bi = kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little;
            CGContextRef ic = CGBitmapContextCreate(a, sw, sh, 8, sw * 4, cs, bi), oc = CGBitmapContextCreate(o, t->w, t->h, 8, t->w * 4, cs, bi);
            CGImageRef im = ic ? CGBitmapContextCreateImage(ic) : 0;
            if (!im || !oc) hr = E_FAIL_;
            else {
                CGContextSetBlendMode(oc, kCGBlendModeCopy);
                CGContextSetInterpolationQuality(oc, t->opt == 1 ? kCGInterpolationLow : t->opt == 2 ? kCGInterpolationMedium : kCGInterpolationHigh);
                CGContextDrawImage(oc, CGRectMake(0, 0, t->w, t->h), im);
                for (uint32_t y = 0; y < t->h; y++) {
                    to_bgra(F_PBGRA, o + (size_t)y * t->w * 4, t->w, o + (size_t)y * t->w * 4, 0, 0);
                    from_bgra(t->fmt, o + (size_t)y * t->w * 4, t->w, tmp.px + (size_t)y * tmp.stride);
                }
            }
            if (im) CGImageRelease(im);
            if (ic) CGContextRelease(ic);
            if (oc) CGContextRelease(oc);
            CGColorSpaceRelease(cs);
        }
        free(a); free(o);
    }
    free(sp);
    if (hr) { free(tmp.px); return hr; }
    if (__atomic_compare_exchange_n(&t->px, &(uint8_t *){0}, tmp.px, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) t->stride = tmp.stride;
    else free(tmp.px);   /* another thread made it first */
    return S_OK_;
}

#define SRC5 src_qi, m_addref, src_release, src_size, src_format, src_res, src_copypal, src_copy
static void *vt_bmp[] = {SRC5, bmp_lock, bmp_setpal, bmp_setres};
static void *vt_frame[] = {SRC5, m_unsupported /* GetMetadataQueryReader */, frame_ctx, m_nothumb};
static void *vt_conv[] = {SRC5, conv_init, conv_can};
static void *vt_scale[] = {SRC5, scale_init};
static void *vt_clip[] = {SRC5, clip_init};
static void *vt_flip[] = {SRC5, flip_init};
static void **src_vt[6] = {vt_bmp, vt_frame, vt_conv, vt_scale, vt_clip, vt_flip};

/* ---------------------------------------------------------------- decoding one frame */
static double num(CFDictionaryRef d, CFStringRef k, double def) {
    CFNumberRef n = d ? CFDictionaryGetValue(d, k) : 0; double v; return n && CFNumberGetValue(n, kCFNumberDoubleType, &v) && v > 0 ? v : def;
}
/* the image's own bytes when they are 8-bit RGB(A), grey(+alpha) or indexed; 0 when they are not */
static int raw_frame(CGImageRef im, int codec, wsrc *f) {
    CGColorSpaceRef cs = CGImageGetColorSpace(im); CGBitmapInfo bi = CGImageGetBitmapInfo(im);
    if (!cs || CGImageGetBitsPerComponent(im) != 8 || bi & kCGBitmapFloatComponents) return 0;
    size_t bpp = CGImageGetBitsPerPixel(im), w = CGImageGetWidth(im), h = CGImageGetHeight(im), bpr = CGImageGetBytesPerRow(im);
    CGImageAlphaInfo ai = CGImageGetAlphaInfo(im); uint32_t order = bi & kCGBitmapByteOrderMask;
    CGColorSpaceModel m = CGColorSpaceGetModel(cs);
    int first = ai == kCGImageAlphaPremultipliedFirst || ai == kCGImageAlphaFirst || ai == kCGImageAlphaNoneSkipFirst;
    int pre = ai == kCGImageAlphaPremultipliedFirst || ai == kCGImageAlphaPremultipliedLast;
    int straight = ai == kCGImageAlphaFirst || ai == kCGImageAlphaLast, little = order == kCGBitmapByteOrder32Little;
    int fmt, ir, ig, ib, ia = -1;   /* byte positions in a pixel */
    if (m == kCGColorSpaceModelRGB && bpp == 32 && (order == kCGBitmapByteOrderDefault || order == kCGBitmapByteOrder32Big || little)) {
        int p[4] = {0, 1, 2, 3};   /* memory order of A,R,G,B (first) or R,G,B,A (last), reversed for a 32-bit little-endian word */
        if (little) { p[0] = 3; p[1] = 2; p[2] = 1; p[3] = 0; }
        if (first) { ia = p[0]; ir = p[1]; ig = p[2]; ib = p[3]; } else { ir = p[0]; ig = p[1]; ib = p[2]; ia = p[3]; }
        if (!pre && !straight) ia = -1;
        /* Windows' PNG and JPEG decoders report an opaque image as 24bppBGR; BMP and TIFF keep 32 bits */
        fmt = pre ? F_PBGRA : straight ? F_BGRA : (codec == 0 || codec == 1) ? F_BGR24 : F_BGR32;
    } else if (m == kCGColorSpaceModelRGB && bpp == 24 && ai == kCGImageAlphaNone) { ir = 0; ig = 1; ib = 2; fmt = F_BGR24; }
    else if (m == kCGColorSpaceModelMonochrome && bpp == 8 && ai == kCGImageAlphaNone) { ir = ig = ib = 0; fmt = F_G8; }
    else if (m == kCGColorSpaceModelMonochrome && bpp == 16 && (pre || straight)) { ir = ig = ib = first ? 1 : 0; ia = first ? 0 : 1; fmt = pre ? F_PBGRA : F_BGRA; }
    else if (m == kCGColorSpaceModelIndexed && bpp == 8 && ai == kCGImageAlphaNone) {
        CGColorSpaceRef base = CGColorSpaceGetBaseColorSpace(cs); size_t n = CGColorSpaceGetColorTableCount(cs);
        if (!base || CGColorSpaceGetModel(base) != kCGColorSpaceModelRGB || !n || n > 256) return 0;
        uint8_t t[768]; CGColorSpaceGetColorTable(cs, t);
        for (size_t i = 0; i < n; i++) f->pal[i] = 0xff000000u | (uint32_t)t[3 * i] << 16 | (uint32_t)t[3 * i + 1] << 8 | t[3 * i + 2];
        f->npal = (uint32_t)n; f->paltype = 0; fmt = F_I8; ir = ig = ib = 0;
    } else return 0;
    CFDataRef d = CGDataProviderCopyData(CGImageGetDataProvider(im)); if (!d) return 0;
    if ((size_t)CFDataGetLength(d) < bpr * (h - 1) + w * bpp / 8 || alloc_px(f, fmt, (uint32_t)w, (uint32_t)h)) { CFRelease(d); return 0; }
    const uint8_t *s = CFDataGetBytePtr(d); size_t B = bpp / 8;
    for (size_t y = 0; y < h; y++) {
        const uint8_t *r = s + y * bpr; uint8_t *o = f->px + y * f->stride;
        if (fmt == F_G8 || fmt == F_I8) { memcpy(o, r, w); continue; }
        for (size_t x = 0; x < w; x++, r += B) {
            uint8_t a = ia >= 0 ? r[ia] : 255;
            if (fmt == F_BGR24) { o[3 * x] = r[ib]; o[3 * x + 1] = r[ig]; o[3 * x + 2] = r[ir]; }
            else put(o + 4 * x, r[ib], r[ig], r[ir], a);
        }
    }
    CFRelease(d); return 1;
}
static HR decode_frame(wdec *dec, uint32_t i, wsrc **out) {
    CGImageRef im = CGImageSourceCreateImageAtIndex(dec->is, i, 0); if (!im) return WE_BADIMAGE;
    wsrc *f = src_new(S_FRAME); if (!f) { CGImageRelease(im); return E_OUTOFMEMORY_; }
    CFDictionaryRef pr = CGImageSourceCopyPropertiesAtIndex(dec->is, i, 0);
    f->dx = num(pr, kCGImagePropertyDPIWidth, 96); f->dy = num(pr, kCGImagePropertyDPIHeight, 96);
    if (pr) CFRelease(pr);
    HR hr = S_OK_;
    if (!raw_frame(im, dec->codec, f)) {   /* 16-bit, float, CMYK, odd layouts: drawn into premultiplied BGRA */
        CGImageAlphaInfo ai = CGImageGetAlphaInfo(im);
        int alpha = !(ai == kCGImageAlphaNone || ai == kCGImageAlphaNoneSkipFirst || ai == kCGImageAlphaNoneSkipLast);
        free(f->px); f->px = 0;
        if (!(hr = alloc_px(f, alpha ? F_PBGRA : F_BGR32, (uint32_t)CGImageGetWidth(im), (uint32_t)CGImageGetHeight(im)))) {
            CGColorSpaceRef cs = CGImageGetColorSpace(im);
            cs = cs && CGColorSpaceGetModel(cs) == kCGColorSpaceModelRGB ? CGColorSpaceRetain(cs) : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CGContextRef c = CGBitmapContextCreate(f->px, f->w, f->h, 8, f->stride, cs,
                (alpha ? kCGImageAlphaPremultipliedFirst : kCGImageAlphaNoneSkipFirst) | kCGBitmapByteOrder32Little);
            if (c) { CGContextSetBlendMode(c, kCGBlendModeCopy); CGContextDrawImage(c, CGRectMake(0, 0, f->w, f->h), im); CGContextRelease(c); }
            else hr = E_FAIL_;
            CGColorSpaceRelease(cs);
            if (!alpha) for (uint32_t y = 0; y < f->h; y++) for (uint32_t x = 0; x < f->w; x++) f->px[(size_t)y * f->stride + 4 * x + 3] = 255;
        }
    }
    CGImageRelease(im);
    if (hr) { src_release(f); return hr; }
    f->ready = 1; ref_add(dec); f->keep = dec; *out = f; return S_OK_;
}

/* ---------------------------------------------------------------- component information */
static WINAPI64 HR info_qi(winfo *t, const wguid *iid, void **o) {
    static const wguid *const dec[] = {&IID_IComponentInfo, &IID_ICodecInfo, &IID_IDecoderInfo, 0}, *const pf[] = {&IID_IComponentInfo, &IID_IPixelFormatInfo, 0};
    return qi(t, iid, o, t->codec >= 0 ? dec : pf);
}
static WINAPI64 uint32_t info_release(winfo *t) { int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST); if (!r) { t->kind = 0; free(t); } return (uint32_t)r; }
/* WICComponentType: WICDecoder 1, WICPixelFormat 0x20 */
static WINAPI64 HR info_type(winfo *t, int *o) { if (!o) return E_INVALIDARG_; *o = t->codec >= 0 ? 1 : 0x20; return S_OK_; }
static WINAPI64 HR info_clsid(winfo *t, wguid *o) { if (!o) return E_INVALIDARG_; *o = t->codec >= 0 ? codecs[t->codec].clsid : fmts[t->fmt].g; return S_OK_; }
static WINAPI64 HR info_signing(winfo *t, uint32_t *o) { if (!o) return E_INVALIDARG_; *o = 1; return S_OK_; }   /* WICComponentSigned */
static WINAPI64 HR info_vendor(winfo *t, wguid *o) { if (!o) return E_INVALIDARG_; *o = GUID_VendorMicrosoft_; return S_OK_; }
/* a string out the WIC way: (capacity, buffer, actual length with the terminator); a null buffer asks the length */
static HR wstr(const char *s, uint32_t cap, uint16_t *b, uint32_t *got) {
    if (!got) return E_INVALIDARG_;
    uint32_t n = (uint32_t)strlen(s) + 1; *got = n;
    if (!b) return cap ? E_INVALIDARG_ : S_OK_;
    if (cap < n) return WE_INSUFFICIENTBUFFER;
    for (uint32_t i = 0; i < n; i++) b[i] = (uint8_t)s[i];
    return S_OK_;
}
static WINAPI64 HR info_author(winfo *t, uint32_t n, uint16_t *b, uint32_t *g) { return wstr("Microsoft", n, b, g); }
static WINAPI64 HR info_version(winfo *t, uint32_t n, uint16_t *b, uint32_t *g) { return wstr("1.0.0.0", n, b, g); }
static WINAPI64 HR info_name(winfo *t, uint32_t n, uint16_t *b, uint32_t *g) { return wstr(t->codec >= 0 ? codecs[t->codec].name : fmts[t->fmt].name, n, b, g); }
static WINAPI64 HR info_container(winfo *t, wguid *o) { if (!o) return E_INVALIDARG_; *o = codecs[t->codec].container; return S_OK_; }
static WINAPI64 HR info_mime(winfo *t, uint32_t n, uint16_t *b, uint32_t *g) { return wstr(codecs[t->codec].mime, n, b, g); }
static WINAPI64 HR info_ext(winfo *t, uint32_t n, uint16_t *b, uint32_t *g) { return wstr(codecs[t->codec].ext, n, b, g); }
static WINAPI64 HR info_anim(winfo *t, int *o) { if (!o) return E_INVALIDARG_; *o = codecs[t->codec].anim; return S_OK_; }
static WINAPI64 HR info_false(winfo *t, int *o) { if (!o) return E_INVALIDARG_; *o = 0; return S_OK_; }
static WINAPI64 HR info_lossless(winfo *t, int *o) { if (!o) return E_INVALIDARG_; *o = codecs[t->codec].lossless; return S_OK_; }
static WINAPI64 HR info_multi(winfo *t, int *o) { if (!o) return E_INVALIDARG_; *o = codecs[t->codec].multi; return S_OK_; }
static WINAPI64 HR info_fmtguid(winfo *t, wguid *o) { if (!o) return E_INVALIDARG_; *o = fmts[t->fmt].g; return S_OK_; }
static WINAPI64 HR info_bpp(winfo *t, uint32_t *o) { if (!o) return E_INVALIDARG_; *o = fmts[t->fmt].bpp; return S_OK_; }
static WINAPI64 HR info_channels(winfo *t, uint32_t *o) { if (!o) return E_INVALIDARG_; *o = fmts[t->fmt].ch; return S_OK_; }
/* the bits of channel i in one pixel, little-endian, as many bytes as a pixel has */
static WINAPI64 HR info_mask(winfo *t, uint32_t i, uint32_t cap, uint8_t *m, uint32_t *got) {
    int f = t->fmt; uint32_t bpp = fmts[f].bpp, n = (bpp + 7) / 8;
    if (!got || i >= fmts[f].ch) return E_INVALIDARG_;
    *got = n;
    if (!m) return S_OK_;
    if (cap < n) return E_INVALIDARG_;
    memset(m, 0, n);
    if (f == F_555 || f == F_565) {
        static const uint16_t k555[3] = {0x001f, 0x03e0, 0x7c00}, k565[3] = {0x001f, 0x07e0, 0xf800};
        uint16_t v = (f == F_555 ? k555 : k565)[i]; m[0] = v & 255; m[1] = v >> 8; return S_OK_;
    }
    if (f == F_BGR101010) { uint32_t v = 0x3ffu << (10 * i); memcpy(m, &v, 4); return S_OK_; }
    if (bpp < 8 || fmts[f].ch == 1) { for (uint32_t k = 0; k < bpp; k++) m[k / 8] |= (uint8_t)(1u << k % 8); return S_OK_; }
    uint32_t per = bpp / (f == F_BGR32 || f == F_RGB32 ? 4 : fmts[f].ch) / 8;   /* bytes per channel; the pad byte is not a channel */
    memset(m + i * per, 0xff, per); return S_OK_;
}
static void *info_vt_dec[] = {info_qi, m_addref, info_release, info_type, info_clsid, info_signing, info_author, info_vendor, info_version,
    info_version, info_name, info_container, m_notimpl /* GetPixelFormats */, info_version, info_author, m_notimpl /* GetDeviceModels */,
    info_mime, info_ext, info_anim, info_false /* chromakey */, info_lossless, info_multi, m_notimpl /* MatchesMimeType */,
    m_notimpl /* GetPatterns */, m_notimpl /* MatchesPattern */, m_notimpl /* CreateInstance */};
static void *info_vt_pf[] = {info_qi, m_addref, info_release, info_type, info_clsid, info_signing, info_author, info_vendor, info_version,
    info_version, info_name, info_fmtguid, m_notimpl /* GetColorContext */, info_bpp, info_channels, info_mask};
static winfo *info_new(int codec, int fmt) {
    winfo *i = mk(sizeof(winfo), codec >= 0 ? info_vt_dec : info_vt_pf, K_INFO); if (i) { i->codec = codec; i->fmt = fmt; } return i;
}

/* ---------------------------------------------------------------- decoder */
static WINAPI64 HR dec_qi(void *t, const wguid *iid, void **o) { static const wguid *const ids[] = {&IID_IDecoder, 0}; return qi(t, iid, o, ids); }
static WINAPI64 uint32_t dec_release(wdec *t) {
    int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST);
    if (!r) { if (t->is) CFRelease(t->is); if (t->data) CFRelease(t->data); t->kind = 0; free(t); }
    return (uint32_t)r;
}
/* WICBitmapDecoderCapabilities: CanDecodeAllImages 2, CanDecodeSomeImages 4 */
static WINAPI64 HR dec_cap(wdec *t, void *stream, uint32_t *o) { if (!o) return E_INVALIDARG_; *o = 2; return S_OK_; }
static WINAPI64 HR dec_container(wdec *t, wguid *o) { if (!o) return E_INVALIDARG_; *o = codecs[t->codec].container; return S_OK_; }
static WINAPI64 HR dec_info(wdec *t, void **o) { if (!o) return E_INVALIDARG_; *o = info_new(t->codec, 0); return *o ? S_OK_ : E_OUTOFMEMORY_; }
static WINAPI64 HR dec_pal(wdec *t, void *p) { return WE_PALETTEUNAVAILABLE; }
static WINAPI64 HR dec_ctx(wdec *t, uint32_t n, void **c, uint32_t *got) { if (!got) return E_INVALIDARG_; *got = 0; return S_OK_; }
static WINAPI64 HR dec_count(wdec *t, uint32_t *o) { if (!o) return E_INVALIDARG_; *o = t->frames; return S_OK_; }
static WINAPI64 HR dec_frame(wdec *t, uint32_t i, void **o) {
    if (!o) return E_INVALIDARG_;
    *o = 0; if (i >= t->frames) return E_INVALIDARG_;
    return decode_frame(t, i, (wsrc **)o);
}
static void *dec_vt[] = {dec_qi, m_addref, dec_release, dec_cap, m_notimpl /* Initialize: decoders come from the factory */,
    dec_container, dec_info, dec_pal, m_unsupported /* GetMetadataQueryReader */, m_nothumb /* GetPreview */, dec_ctx, m_nothumb, dec_count, dec_frame};
static HR dec_from_data(CFDataRef data, void **out) {
    *out = 0;
    CGImageSourceRef is = CGImageSourceCreateWithData(data, 0);
    int codec = is ? codec_of_uti(CGImageSourceGetType(is)) : -1;
    size_t n = is ? CGImageSourceGetCount(is) : 0;
    if (codec < 0 || !n) { if (is) CFRelease(is); CFRelease(data); return WE_COMPONENTNOTFOUND; }   /* no decoder knows these bytes */
    wdec *d = mk(sizeof(wdec), dec_vt, K_DEC); if (!d) { CFRelease(is); CFRelease(data); return E_OUTOFMEMORY_; }
    d->data = data; d->is = is; d->codec = codec; d->frames = (uint32_t)n; *out = d; return S_OK_;
}
/* all of an IStream from where it stands: ISequentialStream::Read is slot 3 */
static CFDataRef read_istream(void *st) {
    CFMutableDataRef d = CFDataCreateMutable(0, 0); uint8_t *b = malloc(65536);
    if (!b) { CFRelease(d); return 0; }
    for (;;) {
        uint32_t got = 0; HR hr = GCALL(HR, ((WINAPI64 HR (*)(void *, void *, uint32_t, uint32_t *))VT(st, 3)), 4, st, b, 65536u, &got);
        if (got) CFDataAppendBytes(d, b, got);
        if (hr < 0) { free(b); CFRelease(d); return 0; }
        if (hr || got < 65536) break;
    }
    free(b); return d;
}

/* ---------------------------------------------------------------- IWICStream */
static WINAPI64 HR stm_qi(void *t, const wguid *iid, void **o) { static const wguid *const ids[] = {&IID_ISeqStream, &IID_IStream_, &IID_IWICStream, 0}; return qi(t, iid, o, ids); }
static WINAPI64 uint32_t stm_release(wstm *t) {
    int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST);
    if (!r) { com_release(t->in); if (t->own) CFRelease(t->own); t->kind = 0; free(t); }
    return (uint32_t)r;
}
#define FWD(slot, n, sig, ...) if (t->in) return GCALL(HR, ((WINAPI64 HR (*)sig)VT(t->in, slot)), n, t->in, __VA_ARGS__);
static WINAPI64 HR stm_read(wstm *t, void *b, uint32_t n, uint32_t *got) {
    FWD(3, 4, (void *, void *, uint32_t, uint32_t *), b, n, got)
    if (!t->mem) return WE_NOTINITIALIZED;
    uint64_t k = t->pos < t->size ? t->size - t->pos : 0; if (k > n) k = n;
    memcpy(b, t->mem + t->pos, (size_t)k); t->pos += k; if (got) *got = (uint32_t)k;
    return k < n ? S_FALSE_ : S_OK_;
}
static WINAPI64 HR stm_write(wstm *t, const void *b, uint32_t n, uint32_t *put_) {
    FWD(4, 4, (void *, const void *, uint32_t, uint32_t *), b, n, put_)
    if (!t->mem) return WE_NOTINITIALIZED;
    if (t->pos + n > t->size) return (HR)0x80030070;   /* STG_E_MEDIUMFULL: a memory stream does not grow */
    memcpy(t->mem + t->pos, b, n); t->pos += n; if (put_) *put_ = n; return S_OK_;
}
static WINAPI64 HR stm_seek(wstm *t, int64_t off, uint32_t origin, uint64_t *np) {
    FWD(5, 4, (void *, int64_t, uint32_t, uint64_t *), off, origin, np)
    if (!t->mem) return WE_NOTINITIALIZED;
    int64_t base = origin == 0 ? 0 : origin == 1 ? (int64_t)t->pos : origin == 2 ? (int64_t)t->size : -1;
    if (base < 0) return E_INVALIDARG_;
    if (base + off < 0 || (uint64_t)(base + off) > t->size) return E_INVALIDARG_;
    t->pos = (uint64_t)(base + off); if (np) *np = t->pos; return S_OK_;
}
/* STATSTG on Windows x64: pwcsName 0, type 8, cbSize 16, mtime/ctime/atime 24..47, grfMode 48, grfLocksSupported 52,
   clsid 56, grfStateBits 72, reserved 76: 80 bytes */
static WINAPI64 HR stm_stat(wstm *t, uint8_t *st, uint32_t flag) {
    FWD(12, 3, (void *, uint8_t *, uint32_t), st, flag)
    if (!st) return E_INVALIDARG_;
    if (!t->mem) return WE_NOTINITIALIZED;
    memset(st, 0, 80); *(uint32_t *)(st + 8) = 2 /* STGTY_STREAM */; memcpy(st + 16, &t->size, 8); return S_OK_;
}
static WINAPI64 HR stm_from_istream(wstm *t, void *in) {
    if (!in) return E_INVALIDARG_;
    if (t->in || t->mem) return WE_WRONGSTATE;
    com_addref(in); t->in = in; return S_OK_;
}
static WINAPI64 HR stm_from_memory(wstm *t, uint8_t *mem, uint32_t n) {
    if (!mem) return E_INVALIDARG_;
    if (t->in || t->mem) return WE_WRONGSTATE;
    t->mem = mem; t->size = n; t->pos = 0; return S_OK_;   /* the caller's memory, read in place as Windows does */
}
static void *stm_vt[] = {stm_qi, m_addref, stm_release, stm_read, stm_write, stm_seek, m_notimpl /* SetSize */, m_notimpl /* CopyTo */,
    m_notimpl /* Commit */, m_notimpl /* Revert */, m_notimpl /* LockRegion */, m_notimpl /* UnlockRegion */, stm_stat, m_notimpl /* Clone */,
    stm_from_istream, m_notimpl /* InitializeFromFilename */, stm_from_memory, m_notimpl /* InitializeFromIStreamRegion */};

/* ---------------------------------------------------------------- factory */
static WINAPI64 HR fac_qi(void *t, const wguid *iid, void **o) { static const wguid *const ids[] = {&IID_IFactory, 0}; return qi(t, iid, o, ids); }
static WINAPI64 uint32_t fac_release(wobj *t) { int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST); if (!r) { t->kind = 0; free(t); } return (uint32_t)r; }
int w64_hpath(const char *, char *, int);   /* k32.c: a Windows path -> the Mac path behind it */
static WINAPI64 HR fac_dec_file(void *t, const uint16_t *name, const wguid *vendor, uint32_t access, int opts, void **o) {
    if (!name || !o) return E_INVALIDARG_;
    char u[4096], p[4096]; size_t n = 0;
    for (size_t i = 0; name[i] && n + 4 < sizeof u; i++) {   /* UTF-16 -> UTF-8, BMP characters */
        uint16_t c = name[i];
        if (c < 0x80) u[n++] = (char)c;
        else if (c < 0x800) { u[n++] = (char)(0xc0 | c >> 6); u[n++] = (char)(0x80 | (c & 63)); }
        else { u[n++] = (char)(0xe0 | c >> 12); u[n++] = (char)(0x80 | (c >> 6 & 63)); u[n++] = (char)(0x80 | (c & 63)); }
    }
    u[n] = 0;
    if (u[0] != '/' && w64_hpath(u, p, sizeof p) <= 0) return (HR)0x80070003;   /* path not found */
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(0, (const uint8_t *)(u[0] == '/' ? u : p), (CFIndex)strlen(u[0] == '/' ? u : p), 0);
    CFDataRef d = 0; CFReadStreamRef rs = url ? CFReadStreamCreateWithFile(0, url) : 0;
    if (rs && CFReadStreamOpen(rs)) {
        CFMutableDataRef m = CFDataCreateMutable(0, 0); uint8_t b[65536]; CFIndex k;
        while ((k = CFReadStreamRead(rs, b, sizeof b)) > 0) CFDataAppendBytes(m, b, k);
        CFReadStreamClose(rs); d = m;
    }
    if (rs) CFRelease(rs);
    if (url) CFRelease(url);
    return d ? dec_from_data(d, o) : (HR)0x80070002;   /* file not found */
}
static WINAPI64 HR fac_dec_stream(void *t, void *st, const wguid *vendor, int opts, void **o) {
    if (!st || !o) return E_INVALIDARG_;
    CFDataRef d = read_istream(st); return d ? dec_from_data(d, o) : E_FAIL_;
}
/* a .NET program here runs on the Mac's own runtime, so the "file handle" WPF passes (FileStream.SafeFileHandle) is a
   POSIX descriptor. A Windows program's HANDLE would need the w64 handle table: not wired, refused by name */
static WINAPI64 HR fac_dec_handle(void *t, uintptr_t h, const wguid *vendor, int opts, void **o) {
    if (!o) return E_INVALIDARG_;
#ifdef DAISY_MANAGED
    struct stat sb; int fd = (int)h;
    if (fstat(fd, &sb) || sb.st_size <= 0) return (HR)0x80070006;   /* invalid handle */
    CFMutableDataRef d = CFDataCreateMutable(0, 0); CFDataSetLength(d, sb.st_size);
    off_t at = 0; ssize_t k;
    while (at < sb.st_size && (k = pread(fd, CFDataGetMutableBytePtr(d) + at, (size_t)(sb.st_size - at), at)) > 0) at += k;
    if (at != sb.st_size) { CFRelease(d); return E_FAIL_; }
    return dec_from_data(d, o);
#else
    return E_NOTIMPL_;
#endif
}
static WINAPI64 HR fac_info(void *t, const wguid *id, void **o) {
    if (!id || !o) return E_INVALIDARG_;
    *o = 0; int f = fmt_of(id);
    for (int i = 0; i < NCODEC; i++) if (geq(id, &codecs[i].clsid)) { *o = info_new(i, 0); return *o ? S_OK_ : E_OUTOFMEMORY_; }
    if (f > F_DC) { *o = info_new(-1, f); return *o ? S_OK_ : E_OUTOFMEMORY_; }
    return WE_COMPONENTNOTFOUND;
}
static WINAPI64 HR fac_nocodec(void *t) { return WE_COMPONENTNOTFOUND; }   /* CreateDecoder/CreateEncoder: no encoders yet */
static WINAPI64 HR fac_palette(void *t, void **o) { if (!o) return E_INVALIDARG_; *o = pal_new(); return *o ? S_OK_ : E_OUTOFMEMORY_; }
static HR new_src(int sk, void **o) { if (!o) return E_INVALIDARG_; *o = src_new(sk); return *o ? S_OK_ : E_OUTOFMEMORY_; }
static WINAPI64 HR fac_conv(void *t, void **o) { return new_src(S_CONV, o); }
static WINAPI64 HR fac_scale(void *t, void **o) { return new_src(S_SCALE, o); }
static WINAPI64 HR fac_clip(void *t, void **o) { return new_src(S_CLIP, o); }
static WINAPI64 HR fac_flip(void *t, void **o) { return new_src(S_FLIP, o); }
static WINAPI64 HR fac_stream(void *t, void **o) { if (!o) return E_INVALIDARG_; *o = mk(sizeof(wstm), stm_vt, K_STM); return *o ? S_OK_ : E_OUTOFMEMORY_; }
/* CreateBitmap(width, height, format, option): WICBitmapCacheOnDemand 0, OnLoad 1, NoCache 2 all keep pixels here */
static WINAPI64 HR fac_bitmap(void *t, uint32_t w, uint32_t h, const wguid *g, int opt, void **o) {
    if (!o || !g) return E_INVALIDARG_;
    *o = 0; int f = fmt_of(g); if (f <= F_DC) return WE_UNSUPPORTEDPIXELFORMAT;
    wsrc *b = src_new(S_BMP); if (!b) return E_OUTOFMEMORY_;
    HR hr = alloc_px(b, f, w, h); if (hr) { src_release(b); return hr; }
    b->ready = 1; *o = b; return S_OK_;
}
static HR bitmap_from(void *src, const wrect *rc, void **o) {
    uint32_t w, h; int f; HR hr;
    if ((hr = s_size(src, &w, &h)) || (hr = s_fmt(src, &f))) return hr;
    wrect r = rc ? *rc : (wrect){0, 0, (int32_t)w, (int32_t)h};
    if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0 || (uint32_t)r.x + (uint32_t)r.w > w || (uint32_t)r.y + (uint32_t)r.h > h) return E_INVALIDARG_;
    wsrc *b = src_new(S_BMP); if (!b) return E_OUTOFMEMORY_;
    if ((hr = alloc_px(b, f, (uint32_t)r.w, (uint32_t)r.h)) || (hr = s_copy(src, &r, b->stride, b->stride * b->h, b->px)) || (hr = s_res(src, &b->dx, &b->dy))) { src_release(b); return hr; }
    if (indexed(f)) s_palette(src, b->pal, &b->npal);
    b->ready = 1; *o = b; return S_OK_;
}
static WINAPI64 HR fac_from_source(void *t, void *src, int opt, void **o) { if (!src || !o) return E_INVALIDARG_; *o = 0; return bitmap_from(src, 0, o); }
static WINAPI64 HR fac_from_rect(void *t, void *src, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void **o) {
    if (!src || !o) return E_INVALIDARG_;
    *o = 0; wrect r = {(int32_t)x, (int32_t)y, (int32_t)w, (int32_t)h}; return bitmap_from(src, &r, o);
}
static WINAPI64 HR fac_from_memory(void *t, uint32_t w, uint32_t h, const wguid *g, uint32_t stride, uint32_t size, const uint8_t *b, void **o) {
    if (!o || !g || !b) return E_INVALIDARG_;
    *o = 0; int f = fmt_of(g); if (f <= F_DC) return WE_UNSUPPORTEDPIXELFORMAT;
    if (!w || !h) return E_INVALIDARG_;
    uint32_t rb = rowbytes(f, w); if (stride < rb || (uint64_t)stride * (h - 1) + rb > size) return E_INVALIDARG_;
    wsrc *s = src_new(S_BMP); if (!s) return E_OUTOFMEMORY_;
    HR hr = alloc_px(s, f, w, h); if (hr) { src_release(s); return hr; }
    for (uint32_t y = 0; y < h; y++) memcpy(s->px + (size_t)y * s->stride, b + (size_t)y * stride, rb);
    s->ready = 1; *o = s; return S_OK_;
}
static void *fac_vt[] = {fac_qi, m_addref, fac_release, fac_dec_file, fac_dec_stream, fac_dec_handle, fac_info, fac_nocodec, fac_nocodec,
    fac_palette, fac_conv, fac_scale, fac_clip, fac_flip, fac_stream, m_notimpl /* CreateColorContext */, m_notimpl /* CreateColorTransformer */,
    fac_bitmap, fac_from_source, fac_from_rect, fac_from_memory, m_notimpl /* FromHBITMAP: w64 GDI bitmaps, next */,
    m_notimpl /* FromHICON */, m_notimpl /* CreateComponentEnumerator */, m_unsupported, m_unsupported, m_unsupported, m_unsupported};

/* ---------------------------------------------------------------- windowscodecs.dll exports */
W64(windowscodecs, WICCreateImagingFactory_Proxy, HR, uint32_t sdk, void **o) {
    if (!o) return E_INVALIDARG_;
    *o = mk(sizeof(wobj), fac_vt, K_FAC); return *o ? S_OK_ : E_OUTOFMEMORY_;
}
W64(windowscodecs, WICConvertBitmapSource, HR, const wguid *dst, void *src, void **o) {
    if (!o) return E_INVALIDARG_;
    *o = 0; wsrc *c = src_new(S_CONV); if (!c) return E_OUTOFMEMORY_;
    HR hr = conv_init(c, src, dst, 0, 0, 0, 0); if (hr) { src_release(c); return hr; }
    *o = c; return S_OK_;
}
W64(windowscodecs, WICCreateBitmapFromSection, HR, uint32_t w, uint32_t h, const wguid *g, void *section, uint32_t stride, uint32_t off, void **o) { return E_NOTIMPL_; }
W64(windowscodecs, WICSetEncoderFormat_Proxy, HR, void *src, void *pal, void *frame, void **o) { return E_NOTIMPL_; }   /* no encoders yet */

/* The *_Proxy exports: one call through the object's vtable, the same as Windows' own. Each line is (name, vtable
   slot, the arguments after `this`). The slot numbers count IUnknown's three and follow wincodec.h's method order */
#define PXU(...) __VA_ARGS__
#define PX(nm, slot, n, P, A) W64(windowscodecs, nm, HR, PXU P) { \
    if (!t) return E_POINTER_; \
    return GCALL(HR, ((WINAPI64 HR (*)P)VT(t, slot)), n, PXU A); }
PX(IEnumString_Next_WIC_Proxy, 3, 4, (void *t, uint32_t n, void *a, void *b), (t, n, a, b))
W64(windowscodecs, IEnumString_Reset_WIC_Proxy, HR, void *t) { if (!t) return E_POINTER_; return GCALL(HR, ((WINAPI64 HR (*)(void *))VT(t, 5)), 1, t); }
PX(IPropertyBag2_Write_Proxy, 4, 4, (void *t, uint32_t n, void *a, void *b), (t, n, a, b))
PX(IWICBitmapClipper_Initialize_Proxy, 8, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICBitmapCodecInfo_DoesSupportAnimation_Proxy, 18, 2, (void *t, void *a), (t, a))
PX(IWICBitmapCodecInfo_DoesSupportLossless_Proxy, 20, 2, (void *t, void *a), (t, a))
PX(IWICBitmapCodecInfo_DoesSupportMultiframe_Proxy, 21, 2, (void *t, void *a), (t, a))
PX(IWICBitmapCodecInfo_GetContainerFormat_Proxy, 11, 2, (void *t, void *a), (t, a))
PX(IWICBitmapDecoder_CopyPalette_Proxy, 7, 2, (void *t, void *a), (t, a))
PX(IWICBitmapDecoder_GetColorContexts_Proxy, 10, 4, (void *t, uint32_t n, void *a, void *b), (t, n, a, b))
PX(IWICBitmapDecoder_GetDecoderInfo_Proxy, 6, 2, (void *t, void *a), (t, a))
PX(IWICBitmapDecoder_GetFrameCount_Proxy, 12, 2, (void *t, void *a), (t, a))
PX(IWICBitmapDecoder_GetFrame_Proxy, 13, 3, (void *t, uint32_t i, void *a), (t, i, a))
PX(IWICBitmapDecoder_GetMetadataQueryReader_Proxy, 8, 2, (void *t, void *a), (t, a))
PX(IWICBitmapDecoder_GetPreview_Proxy, 9, 2, (void *t, void *a), (t, a))
PX(IWICBitmapDecoder_GetThumbnail_Proxy, 11, 2, (void *t, void *a), (t, a))
PX(IWICBitmapEncoder_Commit_Proxy, 11, 1, (void *t), (t))
PX(IWICBitmapEncoder_CreateNewFrame_Proxy, 10, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICBitmapEncoder_GetEncoderInfo_Proxy, 5, 2, (void *t, void *a), (t, a))
PX(IWICBitmapEncoder_GetMetadataQueryWriter_Proxy, 12, 2, (void *t, void *a), (t, a))
PX(IWICBitmapEncoder_Initialize_Proxy, 3, 3, (void *t, void *a, int opt), (t, a, opt))
PX(IWICBitmapEncoder_SetPalette_Proxy, 7, 2, (void *t, void *a), (t, a))
PX(IWICBitmapEncoder_SetThumbnail_Proxy, 8, 2, (void *t, void *a), (t, a))
PX(IWICBitmapFlipRotator_Initialize_Proxy, 8, 3, (void *t, void *a, int opt), (t, a, opt))
PX(IWICBitmapFrameDecode_GetColorContexts_Proxy, 9, 4, (void *t, uint32_t n, void *a, void *b), (t, n, a, b))
PX(IWICBitmapFrameDecode_GetMetadataQueryReader_Proxy, 8, 2, (void *t, void *a), (t, a))
PX(IWICBitmapFrameDecode_GetThumbnail_Proxy, 10, 2, (void *t, void *a), (t, a))
PX(IWICBitmapFrameEncode_Commit_Proxy, 12, 1, (void *t), (t))
PX(IWICBitmapFrameEncode_GetMetadataQueryWriter_Proxy, 13, 2, (void *t, void *a), (t, a))
PX(IWICBitmapFrameEncode_Initialize_Proxy, 3, 2, (void *t, void *a), (t, a))
PX(IWICBitmapFrameEncode_SetColorContexts_Proxy, 7, 3, (void *t, uint32_t n, void *a), (t, n, a))
PX(IWICBitmapFrameEncode_SetResolution_Proxy, 5, 3, (void *t, double x, double y), (t, x, y))
PX(IWICBitmapFrameEncode_SetSize_Proxy, 4, 3, (void *t, uint32_t w, uint32_t h), (t, w, h))
PX(IWICBitmapFrameEncode_SetThumbnail_Proxy, 9, 2, (void *t, void *a), (t, a))
PX(IWICBitmapFrameEncode_WriteSource_Proxy, 11, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICBitmapLock_GetDataPointer_STA_Proxy, 5, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICBitmapLock_GetStride_Proxy, 4, 2, (void *t, void *a), (t, a))
PX(IWICBitmapScaler_Initialize_Proxy, 8, 5, (void *t, void *a, uint32_t w, uint32_t h, int m), (t, a, w, h, m))
PX(IWICBitmapSource_CopyPalette_Proxy, 6, 2, (void *t, void *a), (t, a))
PX(IWICBitmapSource_CopyPixels_Proxy, 7, 5, (void *t, void *r, uint32_t stride, uint32_t size, void *b), (t, r, stride, size, b))
PX(IWICBitmapSource_GetPixelFormat_Proxy, 4, 2, (void *t, void *a), (t, a))
PX(IWICBitmapSource_GetResolution_Proxy, 5, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICBitmapSource_GetSize_Proxy, 3, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICBitmap_Lock_Proxy, 8, 4, (void *t, void *r, uint32_t fl, void *o), (t, r, fl, o))
PX(IWICBitmap_SetPalette_Proxy, 9, 2, (void *t, void *a), (t, a))
PX(IWICBitmap_SetResolution_Proxy, 10, 3, (void *t, double x, double y), (t, x, y))
PX(IWICColorContext_InitializeFromMemory_Proxy, 4, 3, (void *t, void *a, uint32_t n), (t, a, n))
PX(IWICComponentFactory_CreateMetadataWriterFromReader_Proxy, 31, 4, (void *t, void *a, void *b, void *c), (t, a, b, c))
PX(IWICComponentFactory_CreateQueryWriterFromBlockWriter_Proxy, 33, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICComponentInfo_GetCLSID_Proxy, 4, 2, (void *t, void *a), (t, a))
PX(IWICFastMetadataEncoder_Commit_Proxy, 3, 1, (void *t), (t))
PX(IWICFastMetadataEncoder_GetMetadataQueryWriter_Proxy, 4, 2, (void *t, void *a), (t, a))
PX(IWICFormatConverter_Initialize_Proxy, 8, 7, (void *t, void *s, void *g, int dither, void *pal, double alpha, int tr), (t, s, g, dither, pal, alpha, tr))
PX(IWICImagingFactory_CreateBitmapClipper_Proxy, 12, 2, (void *t, void *a), (t, a))
PX(IWICImagingFactory_CreateBitmapFlipRotator_Proxy, 13, 2, (void *t, void *a), (t, a))
PX(IWICImagingFactory_CreateBitmapFromHBITMAP_Proxy, 21, 5, (void *t, void *bm, void *pal, int opt, void *o), (t, bm, pal, opt, o))
PX(IWICImagingFactory_CreateBitmapFromHICON_Proxy, 22, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICImagingFactory_CreateBitmapFromMemory_Proxy, 20, 8, (void *t, uint32_t w, uint32_t h, void *g, uint32_t stride, uint32_t size, void *b, void *o), (t, w, h, g, stride, size, b, o))
PX(IWICImagingFactory_CreateBitmapFromSource_Proxy, 18, 4, (void *t, void *s, int opt, void *o), (t, s, opt, o))
PX(IWICImagingFactory_CreateBitmapScaler_Proxy, 11, 2, (void *t, void *a), (t, a))
PX(IWICImagingFactory_CreateBitmap_Proxy, 17, 6, (void *t, uint32_t w, uint32_t h, void *g, int opt, void *o), (t, w, h, g, opt, o))
PX(IWICImagingFactory_CreateComponentInfo_Proxy, 6, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICImagingFactory_CreateDecoderFromFileHandle_Proxy, 5, 5, (void *t, uintptr_t hnd, void *v, int opt, void *o), (t, hnd, v, opt, o))
PX(IWICImagingFactory_CreateDecoderFromStream_Proxy, 4, 5, (void *t, void *s, void *v, int opt, void *o), (t, s, v, opt, o))
PX(IWICImagingFactory_CreateEncoder_Proxy, 8, 4, (void *t, void *a, void *b, void *c), (t, a, b, c))
PX(IWICImagingFactory_CreateFastMetadataEncoderFromDecoder_Proxy, 24, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICImagingFactory_CreateFastMetadataEncoderFromFrameDecode_Proxy, 25, 3, (void *t, void *a, void *b), (t, a, b))
PX(IWICImagingFactory_CreateFormatConverter_Proxy, 10, 2, (void *t, void *a), (t, a))
PX(IWICImagingFactory_CreatePalette_Proxy, 9, 2, (void *t, void *a), (t, a))
PX(IWICImagingFactory_CreateQueryWriterFromReader_Proxy, 27, 4, (void *t, void *a, void *b, void *c), (t, a, b, c))
PX(IWICImagingFactory_CreateQueryWriter_Proxy, 26, 4, (void *t, void *a, void *b, void *c), (t, a, b, c))
PX(IWICImagingFactory_CreateStream_Proxy, 14, 2, (void *t, void *a), (t, a))
PX(IWICMetadataBlockReader_GetCount_Proxy, 4, 2, (void *t, void *a), (t, a))
PX(IWICMetadataBlockReader_GetReaderByIndex_Proxy, 5, 3, (void *t, uint32_t i, void *a), (t, i, a))
PX(IWICMetadataQueryReader_GetContainerFormat_Proxy, 3, 2, (void *t, void *a), (t, a))
PX(IWICMetadataQueryReader_GetEnumerator_Proxy, 6, 2, (void *t, void *a), (t, a))
PX(IWICPalette_GetColorCount_Proxy, 8, 2, (void *t, void *a), (t, a))
PX(IWICPalette_GetColors_Proxy, 9, 4, (void *t, uint32_t n, void *a, void *b), (t, n, a, b))
PX(IWICPalette_GetType_Proxy, 7, 2, (void *t, void *a), (t, a))
PX(IWICPalette_HasAlpha_Proxy, 12, 2, (void *t, void *a), (t, a))
PX(IWICPalette_InitializeCustom_Proxy, 4, 3, (void *t, void *a, uint32_t n), (t, a, n))
PX(IWICPalette_InitializeFromBitmap_Proxy, 5, 4, (void *t, void *a, uint32_t n, int tr), (t, a, n, tr))
PX(IWICPalette_InitializeFromPalette_Proxy, 6, 2, (void *t, void *a), (t, a))
PX(IWICPalette_InitializePredefined_Proxy, 3, 3, (void *t, int type, int tr), (t, type, tr))
PX(IWICPixelFormatInfo_GetBitsPerPixel_Proxy, 13, 2, (void *t, void *a), (t, a))
PX(IWICPixelFormatInfo_GetChannelCount_Proxy, 14, 2, (void *t, void *a), (t, a))
PX(IWICPixelFormatInfo_GetChannelMask_Proxy, 15, 5, (void *t, uint32_t i, uint32_t n, void *a, void *b), (t, i, n, a, b))
PX(IWICStream_InitializeFromIStream_Proxy, 14, 2, (void *t, void *a), (t, a))
PX(IWICStream_InitializeFromMemory_Proxy, 16, 3, (void *t, void *a, uint32_t n), (t, a, n))
W64(windowscodecs, WICCreateColorContext_Proxy, HR, void *t, void **o) {
    if (!t) return E_POINTER_;
    return GCALL(HR, ((WINAPI64 HR (*)(void *, void **))VT(t, 15)), 2, t, o);
}
#endif
