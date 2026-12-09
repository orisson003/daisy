/* tests/mac64 gl1 (batch 5): an OpenGL program without a window: a CGL context, a framebuffer object, a clear, a
   triangle in the fixed pipeline, glReadPixels back into the program's memory */
#import <Foundation/Foundation.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
int main(void) {
    CGLPixelFormatAttribute at[] = {kCGLPFAAccelerated, kCGLPFAAllowOfflineRenderers, kCGLPFAColorSize, 24, kCGLPFAAlphaSize, 8, 0};
    CGLPixelFormatObj pf = 0; GLint n = 0;
    if (CGLChoosePixelFormat(at, &pf, &n) || !pf) { printf("no pixel format\n"); return 2; }
    CGLContextObj cx = 0;
    if (CGLCreateContext(pf, 0, &cx) || !cx) { printf("no context\n"); return 3; }
    CGLSetCurrentContext(cx);
    GLuint fb, rb; glGenFramebuffersEXT(1, &fb); glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fb);
    glGenRenderbuffersEXT(1, &rb); glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, rb);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, 64, 64);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_RENDERBUFFER_EXT, rb);
    printf("framebuffer complete %d\n", glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT);
    glViewport(0, 0, 64, 64);
    glClearColor(0.25f, 0.5f, 0.75f, 1.0f); glClear(GL_COLOR_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, 64, 0, 64, -1, 1);
    glColor3d(1.0, 0.0, 0.0);
    glBegin(GL_TRIANGLES); glVertex2f(0, 0); glVertex2f(64, 0); glVertex2f(0, 64); glEnd();
    glFinish();
    unsigned char px[2][4];
    glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px[0]);
    glReadPixels(60, 60, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px[1]);
    printf("inside %d %d %d %d, outside %d %d %d %d, error %d\n", px[0][0], px[0][1], px[0][2], px[0][3], px[1][0], px[1][1], px[1][2], px[1][3], glGetError());
    CGLSetCurrentContext(0); CGLDestroyContext(cx); CGLDestroyPixelFormat(pf);
    return 0;
}
