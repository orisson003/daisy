/* A GLX program built for Linux against Debian's libx11-dev and libgl-dev, run on the layer's X11 and GLX (a CGL
   context on Apple's OpenGL, its window's framebuffer an object of the window's size): glXChooseVisual, a window with
   that visual, glXCreateContext, glXMakeCurrent, clear to (0.25, 0.5, 0.75), a green quad over the right half,
   glReadPixels, glXSwapBuffers, then XGetImage of the window shows the same frame. Binding framebuffer 0 must mean the
   window again after the program used its own. BAD on a wrong value; last line "done", status 42. */
#include <X11/Xlib.h>
#include <GL/gl.h>
#include <GL/glx.h>
#include <GL/glext.h>
#include <stdio.h>

typedef void (*bindfb_t)(GLenum, GLuint);
typedef void (*genfb_t)(GLsizei, GLuint *);

int main(void) {
    Display *d = XOpenDisplay(NULL);
    if (!d) { printf("BAD XOpenDisplay\n"); return 1; }
    int maj = 0, min = 0; glXQueryVersion(d, &maj, &min);
    int attr[] = {GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 24, None};
    XVisualInfo *vi = glXChooseVisual(d, DefaultScreen(d), attr);
    if (!vi) { printf("BAD glXChooseVisual\n"); return 1; }
    XSetWindowAttributes swa = {0};
    swa.colormap = XCreateColormap(d, RootWindow(d, vi->screen), vi->visual, AllocNone); swa.event_mask = ExposureMask;
    Window w = XCreateWindow(d, RootWindow(d, vi->screen), 0, 0, 64, 64, 0, vi->depth, InputOutput, vi->visual, CWColormap | CWEventMask, &swa);
    XMapWindow(d, w);
    GLXContext ctx = glXCreateContext(d, vi, NULL, True);
    if (!ctx || !glXMakeCurrent(d, w, ctx)) { printf("BAD context\n"); return 1; }
    printf("GLX %d.%d, GL %s, %s\n", maj, min, (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER));
    /* the program's own framebuffer object, then back to "0": the window */
    genfb_t gen = (genfb_t)glXGetProcAddressARB((const GLubyte *)"glGenFramebuffersEXT");
    bindfb_t bind = (bindfb_t)glXGetProcAddressARB((const GLubyte *)"glBindFramebufferEXT");
    if (!gen || !bind) { printf("BAD glXGetProcAddressARB\n"); return 1; }
    GLuint mine; gen(1, &mine); bind(GL_FRAMEBUFFER_EXT, mine); bind(GL_FRAMEBUFFER_EXT, 0);
    glClearColor(0.25f, 0.5f, 0.75f, 1.0f); glClear(GL_COLOR_BUFFER_BIT);
    glColor3f(0.0f, 1.0f, 0.0f);
    glBegin(GL_QUADS); glVertex2f(0.0f, -1.0f); glVertex2f(1.0f, -1.0f); glVertex2f(1.0f, 1.0f); glVertex2f(0.0f, 1.0f); glEnd();
    unsigned char left[4], right[4];
    glReadPixels(10, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, left); glReadPixels(50, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, right);
    printf("glReadPixels left %02x%02x%02x, right %02x%02x%02x, glGetError %x\n", left[0], left[1], left[2], right[0], right[1], right[2], glGetError());
    if (left[0] != 0x40 || left[1] != 0x80 || left[2] != 0xbf || right[0] || right[1] != 0xff || right[2]) printf("BAD GL pixels\n");
    glXSwapBuffers(d, w);
    XImage *im = XGetImage(d, w, 0, 0, 64, 64, AllPlanes, ZPixmap);
    unsigned long l = XGetPixel(im, 10, 32), r = XGetPixel(im, 50, 32);
    printf("after glXSwapBuffers, XGetImage left %06lx, right %06lx\n", l, r);
    if (l != 0x4080bf || r != 0x00ff00) printf("BAD window pixels\n");
    XDestroyImage(im);
    glXMakeCurrent(d, None, NULL); glXDestroyContext(d, ctx);
    XDestroyWindow(d, w); XCloseDisplay(d);
    printf("done\n");
    return 42;
}
