/* opengl32.dll and the gdi32 pixel-format functions for 64-bit programs (the drawing is w64/glcore.h) */
#include "w64.h"
#include <TargetConditionals.h>
#if TARGET_OS_IOS
/* Desktop OpenGL (<OpenGL/OpenGL.h>) does not exist on iOS/iPadOS; return clean failure/stub values
   so 64-bit apps that probe WGL or import GDI pixel-format functions still link and fall back to D3D/GDI. */
W64(opengl32, wglCreateContext, void *, void *dc) { (void)dc; return 0; }
W64(opengl32, wglCreateContextAttribsARB, void *, void *dc, void *share, const int *at) { (void)dc; (void)share; (void)at; return 0; }
W64(opengl32, wglDeleteContext, int, void *c) { (void)c; return 1; }
W64(opengl32, wglMakeCurrent, int, void *dc, void *c) { (void)dc; (void)c; return 0; }
W64(opengl32, wglGetCurrentContext, void *, void) { return 0; }
W64(opengl32, wglGetCurrentDC, void *, void) { return 0; }
W64(opengl32, wglGetProcAddress, void *, const char *n) { (void)n; return 0; }
W64(opengl32, wglSwapBuffers, int, void *dc) { (void)dc; return 0; }
W64(gdi32, ChoosePixelFormat, int, void *dc, const void *pfd) { (void)dc; (void)pfd; return 1; }
W64(gdi32, SetPixelFormat, int, void *dc, int f, const void *pfd) { (void)dc; (void)f; (void)pfd; return 1; }
W64(gdi32, GetPixelFormat, int, void *dc) { (void)dc; return 1; }
W64(gdi32, DescribePixelFormat, int, void *dc, int f, uint32_t sz, uint8_t *p) { (void)dc; (void)f; (void)sz; (void)p; return 1; }
W64(gdi32, SwapBuffers, int, void *dc) { (void)dc; return 0; }
#else
#include "glcore.h"
NSView *w64_dc_view(void *dc);
void *w64_find_native(const char *dll, const char *fn);

static int g_core_next;   /* wglCreateContextAttribsARB asked for 3.0 or newer */
W64(opengl32, wglCreateContext, void *, void *dc) { return glc_create(g_core_next, 0); }
W64(opengl32, wglCreateContextAttribsARB, void *, void *dc, void *share, const int *at) { return glc_create(glc_wants_core(at), share); }
W64(opengl32, wglDeleteContext, int, void *c) { glc_destroy(c); return 1; }
W64(opengl32, wglMakeCurrent, int, void *dc, void *c) { return glc_make_current(c, c ? w64_dc_view(dc) : nil, dc); }
W64(opengl32, wglGetCurrentContext, void *, void) { return t_glc; }
W64(opengl32, wglGetCurrentDC, void *, void) { return t_dc; }
W64(opengl32, wglShareLists, int, void *a, void *b) { return 1; }
W64(opengl32, glTexStorage1D, void, GLenum t, GLsizei l, GLenum i, GLsizei w) { glc_TexStorage1D(t, l, i, w); }
W64(opengl32, glTexStorage2D, void, GLenum t, GLsizei l, GLenum i, GLsizei w, GLsizei h) { glc_TexStorage2D(t, l, i, w, h); }
W64(opengl32, glTexStorage3D, void, GLenum t, GLsizei l, GLenum i, GLsizei w, GLsizei h, GLsizei d) { glc_TexStorage3D(t, l, i, w, h, d); }
W64(opengl32, wglGetProcAddress, void *, const char *n) {
    void *f = n ? w64_find_native("opengl32.dll", n) : 0;
    if (glc_trace() && !f) fprintf(stderr, "gl: wglGetProcAddress(%s) = 0\n", n ? n : "(null)");
    return f;
}
W64(opengl32, wglSwapIntervalEXT, int, int i) { return 1; }
W64(opengl32, wglGetSwapIntervalEXT, int, void) { return 1; }
W64(opengl32, wglGetExtensionsStringARB, const char *, void *dc) { return glc_wgl_ext; }
W64(opengl32, wglGetExtensionsStringEXT, const char *, void) { return glc_wgl_ext; }
W64(opengl32, wglChoosePixelFormatARB, int, void *dc, const int *ia, const float *fa, uint32_t max, int *f, uint32_t *n) { if (f && max) f[0] = 1; if (n) *n = 1; return 1; }
W64(opengl32, wglGetPixelFormatAttribivARB, int, void *dc, int fmt, int layer, uint32_t n, const int *at, int *v) { for (uint32_t i = 0; i < n; i++) v[i] = glc_pf_attr(at[i]); return 1; }
W64(opengl32, wglGetPixelFormatAttribfvARB, int, void *dc, int fmt, int layer, uint32_t n, const int *at, float *v) { for (uint32_t i = 0; i < n; i++) v[i] = (float)glc_pf_attr(at[i]); return 1; }
W64(opengl32, wglSwapLayerBuffers, int, void *dc, uint32_t planes) { return glc_swap(); }
W64(opengl32, wglUseFontBitmapsA, int, void *dc, uint32_t first, uint32_t count, uint32_t base) { return 1; }
W64(opengl32, wglUseFontBitmapsW, int, void *dc, uint32_t first, uint32_t count, uint32_t base) { return 1; }
W64(opengl32, wglChoosePixelFormat, int, void *dc, const void *pfd) { return 1; }
W64(opengl32, wglSetPixelFormat, int, void *dc, int f, const void *pfd) { return 1; }
W64(opengl32, wglDescribePixelFormat, int, void *dc, int f, uint32_t sz, uint8_t *p) { if (p && sz >= 40) glc_pfd(p); return 1; }
W64(opengl32, wglSwapBuffers, int, void *dc) { return glc_swap(); }
W64(gdi32, ChoosePixelFormat, int, void *dc, const void *pfd) { return 1; }
W64(gdi32, SetPixelFormat, int, void *dc, int f, const void *pfd) { return 1; }
W64(gdi32, GetPixelFormat, int, void *dc) { return 1; }
W64(gdi32, DescribePixelFormat, int, void *dc, int f, uint32_t sz, uint8_t *p) { if (p && sz >= 40) glc_pfd(p); return 1; }
W64(gdi32, SwapBuffers, int, void *dc) { return glc_swap(); }

#include "gl_gen64.h"
#endif
