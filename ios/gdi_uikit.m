/* GDI 2D bitmap / DIBSection / BitBlt / StretchBlt & font-handle bridge for iOS / iPadOS.
 * Compiled with -DPE2_IOS_GDI (suppressing the stub GDI section in runtime/client_misc.c).
 */
#import "daisy_ios.h"
#import <QuartzCore/QuartzCore.h>
#include <pthread.h>
#include <stdlib.h>

enum { bitmapBase = 0x51000, dcBase = 0x52000, stockBase = 0x53000, brushBase = 0x54000 };

typedef struct {
    uint8_t *bits;
    uint32_t width, height, stride, depth;
    uint32_t masks[3], palette[256];
    bool topDown;
} GdiBitmap;

typedef struct {
    bool used;
    uint32_t bitmap, font;
    uint32_t bkColor, textColor, bkMode, textAlign, mapMode, stretchMode;
} GdiMemDC;

typedef struct {
    uint32_t window;
    GdiBitmap pixels;
    bool dirty;
} GdiScreenSurface;

static GdiBitmap g_bitmaps[512];
static GdiMemDC g_dcs[128];
static GdiScreenSurface g_surfaces[64];
static uint32_t g_brush_next = brushBase;
static pthread_mutex_t g_surface_lock = PTHREAD_MUTEX_INITIALIZER;

static GdiBitmap *bitmapFor(uint32_t handle) {
    uint32_t i = handle - bitmapBase;
    return i < sizeof(g_bitmaps) / sizeof(*g_bitmaps) && g_bitmaps[i].bits ? &g_bitmaps[i] : NULL;
}
static GdiMemDC *contextFor(uint32_t handle) {
    uint32_t i = handle - dcBase;
    return i < sizeof(g_dcs) / sizeof(*g_dcs) && g_dcs[i].used ? &g_dcs[i] : NULL;
}

void pe2_ios_drop_gdi_surface(uint32_t handle) {
    pthread_mutex_lock(&g_surface_lock);
    for (size_t i = 0; i < sizeof(g_surfaces) / sizeof(*g_surfaces); ++i) {
        if (g_surfaces[i].window == handle) {
            free(g_surfaces[i].pixels.bits);
            g_surfaces[i] = (GdiScreenSurface){0};
            break;
        }
    }
    pthread_mutex_unlock(&g_surface_lock);
}

static GdiScreenSurface *surfaceForLocked(uint32_t handle) {
    int32_t width = 0, height = 0;
    if (!pe2_ios_client_size(handle, &width, &height) || width <= 0 || height <= 0 || width > 4096 || height > 4096)
        return NULL;
    GdiScreenSurface *surface = NULL;
    for (size_t i = 0; i < sizeof(g_surfaces) / sizeof(*g_surfaces); ++i) {
        if (!g_surfaces[i].window && !surface) surface = &g_surfaces[i];
        if (g_surfaces[i].window == handle) { surface = &g_surfaces[i]; break; }
    }
    if (!surface) return NULL;
    if (surface->window && surface->pixels.width == (uint32_t)width && surface->pixels.height == (uint32_t)height)
        return surface;
    uint8_t *bits = calloc((size_t)width * (size_t)height, 4);
    if (!bits) return NULL;
    free(surface->pixels.bits);
    *surface = (GdiScreenSurface){
        .window = handle,
        .pixels = {
            .bits = bits, .width = (uint32_t)width, .height = (uint32_t)height,
            .stride = (uint32_t)width * 4, .depth = 32, .topDown = true
        }
    };
    return surface;
}

static uint32_t allocBitmapSlot(GdiBitmap bm) {
    for (size_t i = 0; i < sizeof(g_bitmaps) / sizeof(*g_bitmaps); ++i) {
        if (g_bitmaps[i].bits) continue;
        bm.bits = lo_alloc(bm.stride * bm.height ? bm.stride * bm.height : 4, 1);
        if (!bm.bits) break;
        g_bitmaps[i] = bm;
        return bitmapBase + (uint32_t)i;
    }
    set_last_error(8);
    return 0;
}

NATIVE(user32, GetDC, 1) {
    int32_t w = 0, h = 0;
    if (!a[0]) return 0x10000; /* desktop DC */
    return pe2_ios_client_size(a[0], &w, &h) ? a[0] : 0;
}
NATIVE(user32, ReleaseDC, 2) {
    if (!a[0] && a[1] == 0x10000) return 1;
    int32_t w = 0, h = 0;
    return a[0] == a[1] && pe2_ios_client_size(a[0], &w, &h);
}

NATIVE(gdi32, GetDeviceCaps, 2) {
    uint32_t dw = 1024, dh = 768;
    pe2_display_size(&dw, &dh);
    switch (a[1]) {
        case 8: return dw;          /* HORZRES */
        case 10: return dh;         /* VERTRES */
        case 12: return 32;         /* BITSPIXEL */
        case 14: return 1;          /* PLANES */
        case 88: case 90: return 96;/* LOGPIXELSX / Y */
        case 116: return 60;        /* VREFRESH */
        case 24: return 0xffffffff; /* NUMCOLORS */
        default: return 0;
    }
}
NATIVE(gdi32, GetStockObject, 1) { return a[0] <= 19 ? stockBase + a[0] : 0; }
NATIVE(gdi32, CreateCompatibleDC, 1) {
    for (size_t i = 0; i < sizeof(g_dcs) / sizeof(*g_dcs); ++i) {
        if (!g_dcs[i].used) {
            g_dcs[i] = (GdiMemDC){.used = true, .bitmap = stockBase + 32, .bkMode = 1, .mapMode = 1, .stretchMode = 1};
            return dcBase + (uint32_t)i;
        }
    }
    set_last_error(8);
    return 0;
}
NATIVE(gdi32, DeleteDC, 1) {
    GdiMemDC *dc = contextFor(a[0]);
    if (!dc) { set_last_error(6); return 0; }
    *dc = (GdiMemDC){0};
    return 1;
}
NATIVE(gdi32, CreateCompatibleBitmap, 3) {
    int32_t w = (int32_t)a[1], h = (int32_t)a[2];
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    if (w > 4096 || h > 4096) { set_last_error(87); return 0; }
    GdiBitmap bm = {.width = (uint32_t)w, .height = (uint32_t)h, .stride = (uint32_t)w * 4, .depth = 32, .topDown = true};
    return allocBitmapSlot(bm);
}
NATIVE(gdi32, CreateDIBSection, 6) {
    if (!a[1] || a[2] || a[4]) { set_last_error(87); return 0; }
    if (a[3]) *(uint32_t *)P(a[3]) = 0;
    const uint32_t *header = P(a[1]);
    int32_t width = (int32_t)header[1], signedHeight = (int32_t)header[2];
    uint32_t depth = header[3] >> 16, compression = header[4];
    if (header[0] < 40 || width <= 0 || width > 4096 || !signedHeight ||
        signedHeight < -4096 || signedHeight > 4096 ||
        (depth != 8 && depth != 16 && depth != 24 && depth != 32) ||
        (compression && (compression != 3 || (depth != 16 && depth != 32)))) {
        set_last_error(87);
        return 0;
    }
    GdiBitmap bm = {
        .width = (uint32_t)width, .height = (uint32_t)abs(signedHeight),
        .depth = depth, .topDown = signedHeight < 0,
        .stride = (((uint32_t)width * depth + 31u) / 32u) * 4u
    };
    if (compression == 3) {
        memcpy(bm.masks, header + 10, sizeof(bm.masks));
        if (!bm.masks[0] || !bm.masks[1] || !bm.masks[2]) { set_last_error(87); return 0; }
    } else if (depth == 16) {
        bm.masks[0] = 0x7c00;
        bm.masks[1] = 0x03e0;
        bm.masks[2] = 0x001f;
    } else if (depth == 8) {
        uint32_t entries = header[8] ? MIN(header[8], 256u) : 256u;
        memcpy(bm.palette, (const uint8_t *)header + header[0], entries * sizeof(uint32_t));
    }
    uint32_t hbm = allocBitmapSlot(bm);
    if (!hbm) return 0;
    if (a[3]) *(uint32_t *)P(a[3]) = A32(bitmapFor(hbm)->bits);
    return hbm;
}
NATIVE(gdi32, SelectObject, 2) {
    GdiMemDC *dc = contextFor(a[0]);
    if (dc) {
        if (bitmapFor(a[1]) || a[1] == stockBase + 32) {
            uint32_t old = dc->bitmap;
            dc->bitmap = a[1];
            return old;
        }
        uint32_t old = dc->font;
        dc->font = a[1];
        return old ? old : stockBase;
    }
    uint32_t r = pe2_ios_select_font(a[0], a[1]);
    return r ? r : stockBase;
}
NATIVE(gdi32, GetCurrentObject, 2) {
    GdiMemDC *dc = contextFor(a[0]);
    if (!dc) return 0;
    if (a[1] == 7) return dc->bitmap; /* OBJ_BITMAP */
    if (a[1] == 6) return dc->font;   /* OBJ_FONT */
    return 0;
}
NATIVE(gdi32, DeleteObject, 1) {
    GdiBitmap *bm = bitmapFor(a[0]);
    if (!bm) {
        if (a[0] >= stockBase && a[0] < brushBase + 65536) return 1;
        return pe2_ios_delete_font(a[0]);
    }
    for (size_t i = 0; i < sizeof(g_dcs) / sizeof(*g_dcs); ++i)
        if (g_dcs[i].used && g_dcs[i].bitmap == a[0]) return 0;
    lo_free(bm->bits);
    *bm = (GdiBitmap){0};
    return 1;
}

static uint8_t *pixelAt(GdiBitmap *img, uint32_t x, uint32_t y) {
    uint32_t row = img->topDown ? y : img->height - 1 - y;
    return img->bits + (size_t)row * img->stride + (size_t)x * (img->depth / 8);
}
static uint8_t expandChannel(uint32_t value, uint32_t mask) {
    unsigned shift = (unsigned)__builtin_ctz(mask);
    return (uint8_t)(((uint64_t)((value & mask) >> shift) * 255u) / (mask >> shift));
}
static uint32_t readPixel(GdiBitmap *img, const uint8_t *pixel) {
    if (img->depth == 8) return img->palette[*pixel];
    if (!img->masks[0]) return pixel[0] | ((uint32_t)pixel[1] << 8) | ((uint32_t)pixel[2] << 16);
    uint32_t packed = 0;
    memcpy(&packed, pixel, img->depth / 8);
    return ((uint32_t)expandChannel(packed, img->masks[0]) << 16) |
           ((uint32_t)expandChannel(packed, img->masks[1]) << 8) |
           (uint32_t)expandChannel(packed, img->masks[2]);
}

CGImageRef pe2_ios_copy_gdi_frame(uint32_t handle) {
    if (pthread_mutex_trylock(&g_surface_lock) != 0) return NULL;
    CFDataRef data = NULL;
    uint32_t width = 0, height = 0, stride = 0;
    for (size_t i = 0; i < sizeof(g_surfaces) / sizeof(*g_surfaces); ++i) {
        GdiScreenSurface *s = &g_surfaces[i];
        if (s->window != handle || !s->dirty) continue;
        width = s->pixels.width;
        height = s->pixels.height;
        stride = s->pixels.stride;
        data = CFDataCreate(kCFAllocatorDefault, s->pixels.bits, (CFIndex)((size_t)stride * height));
        if (data) s->dirty = false;
        break;
    }
    pthread_mutex_unlock(&g_surface_lock);
    if (!data) return NULL;
    CGDataProviderRef prov = CGDataProviderCreateWithCFData(data);
    CFRelease(data);
    if (!prov) return NULL;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGImageRef frame = CGImageCreate(width, height, 8, 32, stride, cs,
                                     kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst,
                                     prov, NULL, false, kCGRenderingIntentDefault);
    CGColorSpaceRelease(cs);
    CGDataProviderRelease(prov);
    return frame;
}

typedef enum { blitFailed, blitCopied, blitClipped } BlitResult;
static BlitResult doBitBlt(GdiBitmap *dst, GdiBitmap *src, bool memDst, const uint32_t *a) {
    if (!dst || !src) { set_last_error(6); return blitFailed; }
    if (memDst && (dst->depth != src->depth || memcmp(dst->masks, src->masks, sizeof(dst->masks)))) {
        set_last_error(50);
        return blitFailed;
    }
    int64_t dx = (int32_t)a[1], dy = (int32_t)a[2], sx = (int32_t)a[6], sy = (int32_t)a[7];
    int64_t left = MAX(0, MAX(-dx, -sx)), top = MAX(0, MAX(-dy, -sy));
    int64_t right = MIN((int32_t)a[3], MIN((int64_t)dst->width - dx, (int64_t)src->width - sx));
    int64_t bottom = MIN((int32_t)a[4], MIN((int64_t)dst->height - dy, (int64_t)src->height - sy));
    if (right <= left || bottom <= top) return blitClipped;
    uint32_t width = (uint32_t)(right - left), rows = (uint32_t)(bottom - top);
    uint32_t srcBpp = src->depth / 8;
    for (uint32_t i = 0; i < rows; ++i) {
        uint32_t row = dst == src && dy > sy ? rows - 1 - i : i;
        uint8_t *out = pixelAt(dst, (uint32_t)(dx + left), (uint32_t)(dy + top + row));
        const uint8_t *in = pixelAt(src, (uint32_t)(sx + left), (uint32_t)(sy + top + row));
        if (memDst || (src->depth == 32 && !src->masks[0])) {
            memmove(out, in, (size_t)width * srcBpp);
        } else if (src->depth == 16 && src->masks[0] == 0xf800 && src->masks[1] == 0x07e0 && src->masks[2] == 0x001f) {
            const uint16_t *rgb = (const uint16_t *)in;
            uint32_t *bgra = (uint32_t *)out;
            for (uint32_t x = 0; x < width; ++x) {
                uint32_t r = rgb[x] >> 11, g = (rgb[x] >> 5) & 63, b = rgb[x] & 31;
                bgra[x] = ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
            }
        } else {
            for (uint32_t x = 0; x < width; ++x) {
                uint32_t rgb = readPixel(src, in + (size_t)x * srcBpp);
                memcpy(out + (size_t)x * 4, &rgb, 4);
            }
        }
    }
    return blitCopied;
}

NATIVE(gdi32, BitBlt, 9) {
    if (a[8] != 0x00cc0020) { set_last_error(50); return 0; } /* SRCCOPY */
    GdiMemDC *dstDC = contextFor(a[0]), *srcDC = contextFor(a[5]);
    if (dstDC && srcDC) return doBitBlt(bitmapFor(dstDC->bitmap), bitmapFor(srcDC->bitmap), true, a) != blitFailed;

    pthread_mutex_lock(&g_surface_lock);
    GdiScreenSurface *dstSurf = dstDC ? NULL : surfaceForLocked(a[0]);
    GdiScreenSurface *srcSurf = srcDC ? NULL : surfaceForLocked(a[5]);
    GdiBitmap *dst = dstDC ? bitmapFor(dstDC->bitmap) : (dstSurf ? &dstSurf->pixels : NULL);
    GdiBitmap *src = srcDC ? bitmapFor(srcDC->bitmap) : (srcSurf ? &srcSurf->pixels : NULL);
    BlitResult r = doBitBlt(dst, src, dstDC != NULL, a);
    if (r == blitCopied && dstSurf) dstSurf->dirty = true;
    pthread_mutex_unlock(&g_surface_lock);
    return r != blitFailed;
}

NATIVE(gdi32, StretchBlt, 11) {
    if (a[10] != 0x00cc0020) return 1;
    if (a[3] == a[8] && a[4] == a[9]) {
        uint32_t b[9] = {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[10]};
        return n_gdi32_BitBlt(b);
    }
    GdiMemDC *dstDC = contextFor(a[0]), *srcDC = contextFor(a[5]);
    pthread_mutex_lock(&g_surface_lock);
    GdiScreenSurface *dstSurf = dstDC ? NULL : surfaceForLocked(a[0]);
    GdiScreenSurface *srcSurf = srcDC ? NULL : surfaceForLocked(a[5]);
    GdiBitmap *dst = dstDC ? bitmapFor(dstDC->bitmap) : (dstSurf ? &dstSurf->pixels : NULL);
    GdiBitmap *src = srcDC ? bitmapFor(srcDC->bitmap) : (srcSurf ? &srcSurf->pixels : NULL);
    if (!dst || !src) { pthread_mutex_unlock(&g_surface_lock); return 0; }
    int32_t dx = (int32_t)a[1], dy = (int32_t)a[2], dw = (int32_t)a[3], dh = (int32_t)a[4];
    int32_t sx = (int32_t)a[6], sy = (int32_t)a[7], sw = (int32_t)a[8], sh = (int32_t)a[9];
    if (dw > 0 && dh > 0 && sw > 0 && sh > 0) {
        uint32_t srcBpp = src->depth / 8;
        for (int32_t y = 0; y < dh; ++y) {
            int32_t ty = dy + y;
            if (ty < 0 || (uint32_t)ty >= dst->height) continue;
            int32_t fy = sy + (int32_t)((int64_t)y * sh / dh);
            if (fy < 0 || (uint32_t)fy >= src->height) continue;
            for (int32_t x = 0; x < dw; ++x) {
                int32_t tx = dx + x;
                if (tx < 0 || (uint32_t)tx >= dst->width) continue;
                int32_t fx = sx + (int32_t)((int64_t)x * sw / dw);
                if (fx < 0 || (uint32_t)fx >= src->width) continue;
                uint32_t rgb = readPixel(src, pixelAt(src, (uint32_t)fx, (uint32_t)fy));
                uint8_t *out = pixelAt(dst, (uint32_t)tx, (uint32_t)ty);
                if (dst->depth == 32) memcpy(out, &rgb, 4);
                else if (dst->depth == src->depth) memcpy(out, pixelAt(src, (uint32_t)fx, (uint32_t)fy), srcBpp);
            }
        }
        if (dstSurf) dstSurf->dirty = true;
    }
    pthread_mutex_unlock(&g_surface_lock);
    return 1;
}

/* Additional GDI routines used by D3DX / classic Win32 games (replacing client_misc.c's stubs under PE2_IOS_GDI). */
NATIVE(gdi32, CreateFontIndirectA, 1) {
    const int32_t *lf = P(a[0]);
    const char *face = a[0] ? (const char *)P(a[0] + 28) : "";
    return pe2_ios_create_font(lf ? lf[0] : 12, face);
}
NATIVE(gdi32, CreateFontIndirectW, 1) {
    const int32_t *lf = P(a[0]);
    char *face = a[0] ? w2u(P(a[0] + 28)) : NULL;
    uint32_t h = pe2_ios_create_font(lf ? lf[0] : 12, face ? face : "");
    free(face);
    return h;
}
NATIVE(gdi32, CreateSolidBrush, 1) { return ++g_brush_next; }
NATIVE(gdi32, SetBkColor, 2) { GdiMemDC *dc = contextFor(a[0]); uint32_t old = dc ? dc->bkColor : 0; if (dc) dc->bkColor = a[1]; return old; }
NATIVE(gdi32, SetBkMode, 2) { GdiMemDC *dc = contextFor(a[0]); uint32_t old = dc ? dc->bkMode : 1; if (dc) dc->bkMode = a[1]; return old; }
NATIVE(gdi32, SetTextColor, 2) { GdiMemDC *dc = contextFor(a[0]); uint32_t old = dc ? dc->textColor : 0; if (dc) dc->textColor = a[1]; return old; }
NATIVE(gdi32, SetTextAlign, 2) { GdiMemDC *dc = contextFor(a[0]); uint32_t old = dc ? dc->textAlign : 0; if (dc) dc->textAlign = a[1]; return old; }
NATIVE(gdi32, SetMapMode, 2) { GdiMemDC *dc = contextFor(a[0]); uint32_t old = dc ? dc->mapMode : 1; if (dc) dc->mapMode = a[1]; return old; }
NATIVE(gdi32, SetStretchBltMode, 2) { GdiMemDC *dc = contextFor(a[0]); uint32_t old = dc ? dc->stretchMode : 1; if (dc) dc->stretchMode = a[1]; return old; }
NATIVE(gdi32, MoveToEx, 4) { return 1; }
NATIVE(gdi32, ExtTextOutA, 8) { return 1; }
NATIVE(gdi32, ExtTextOutW, 8) { return 1; }
NATIVE(gdi32, SetPixel, 4) { return a[3]; }
NATIVE(gdi32, GetPixel, 3) { return 0; }
NATIVE(gdi32, SetBitmapBits, 3) {
    GdiBitmap *bm = bitmapFor(a[0]);
    if (!bm || !a[2]) return 0;
    size_t cap = (size_t)bm->stride * bm->height;
    size_t n = a[1] < cap ? a[1] : cap;
    memcpy(bm->bits, P(a[2]), n);
    return (uint32_t)n;
}
NATIVE(gdi32, GetDIBits, 7) { return 0; }
NATIVE(gdi32, GetObjectA, 3) {
    GdiBitmap *bm = bitmapFor(a[0]);
    if (bm && a[2] && a[1] >= 24) {
        uint32_t info[6] = {0, bm->width, bm->height, bm->stride, 1u | (bm->depth << 16), A32(bm->bits)};
        memcpy(P(a[2]), info, sizeof(info));
        return 24;
    }
    if (a[2]) memset(P(a[2]), 0, a[1]);
    return a[1];
}
NATIVE(gdi32, GetObjectW, 3) { return n_gdi32_GetObjectA(a); }
static void fillTextMetrics(uint32_t *t) { memset(t, 0, 56); t[0] = 16; t[1] = 13; t[2] = 3; t[5] = 8; t[6] = 16; t[7] = 400; }
NATIVE(gdi32, GetTextMetricsA, 2) { if (a[1]) fillTextMetrics(P(a[1])); return 1; }
NATIVE(gdi32, GetTextMetricsW, 2) { if (a[1]) fillTextMetrics(P(a[1])); return 1; }
NATIVE(gdi32, GetOutlineTextMetricsA, 3) { return 0; }
NATIVE(gdi32, GetGlyphOutlineA, 7) { return 0xffffffff; }
NATIVE(gdi32, GetGlyphOutlineW, 7) { return 0xffffffff; }
NATIVE(gdi32, GetCharacterPlacementA, 6) { return 0; }
NATIVE(gdi32, GetCharacterPlacementW, 6) { return 0; }
NATIVE(gdi32, GetFontLanguageInfo, 1) { return 0; }
