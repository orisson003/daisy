/* SDL2 + OpenGL built for Linux against Debian's libsdl2-dev, libgl-dev and libegl-dev, run on the Mac's SDL2 and
   Apple's OpenGL (docs/LINUX.md section 6). A hidden window gets a GL 2.1 context; the drawing goes to a framebuffer
   object (a hidden window's own framebuffer has no pixels to read back), whose functions come only from
   SDL_GL_GetProcAddress, so the table of guest-callable entries is what makes them work; glClearColor comes from
   glXGetProcAddressARB and glGetString from eglGetProcAddress, the other two ways a Linux program asks. Clear to
   (0.2, 0.4, 0.6), draw a red triangle over the lower middle, read two pixels with glReadPixels. A name the Mac's
   OpenGL does not have must come back NULL. BAD on a wrong value; last line "done", status 42. */
#include <SDL.h>
#include <SDL_opengl.h>
/* glXGetProcAddressARB as GL/glx.h declares it (that header needs X11's, which a Mac build of this test does not have) */
extern void (*glXGetProcAddressARB(const GLubyte *name))(void);
#define EGL_NO_X11 1
#include <EGL/egl.h>
#include <stdio.h>
#include <string.h>

typedef void (*genfb_t)(GLsizei, GLuint *);
typedef void (*bindfb_t)(GLenum, GLuint);
typedef void (*fbrb_t)(GLenum, GLenum, GLenum, GLuint);
typedef void (*rbstore_t)(GLenum, GLenum, GLsizei, GLsizei);
typedef GLenum (*status_t)(GLenum);
typedef void (*clearcolor_t)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef const GLubyte *(*getstring_t)(GLenum);

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    if (SDL_Init(SDL_INIT_VIDEO)) { printf("BAD SDL_Init: %s\n", SDL_GetError()); return 1; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2); SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_Window *w = SDL_CreateWindow("DAISY Linux GL", 0, 0, 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!w) { printf("BAD window: %s\n", SDL_GetError()); return 1; }
    SDL_GLContext ctx = SDL_GL_CreateContext(w);
    if (!ctx) { printf("BAD context: %s\n", SDL_GetError()); return 1; }
    getstring_t gs = (getstring_t)eglGetProcAddress("glGetString");
    if (!gs) { printf("BAD eglGetProcAddress(glGetString) is NULL\n"); return 1; }
    printf("GL %s, %s\n", (const char *)gs(GL_VERSION), (const char *)glGetString(GL_RENDERER));
    genfb_t genfb = (genfb_t)SDL_GL_GetProcAddress("glGenFramebuffersEXT");
    bindfb_t bindfb = (bindfb_t)SDL_GL_GetProcAddress("glBindFramebufferEXT");
    genfb_t genrb = (genfb_t)SDL_GL_GetProcAddress("glGenRenderbuffersEXT");
    bindfb_t bindrb = (bindfb_t)SDL_GL_GetProcAddress("glBindRenderbufferEXT");
    rbstore_t rbstore = (rbstore_t)SDL_GL_GetProcAddress("glRenderbufferStorageEXT");
    fbrb_t fbrb = (fbrb_t)SDL_GL_GetProcAddress("glFramebufferRenderbufferEXT");
    status_t status = (status_t)SDL_GL_GetProcAddress("glCheckFramebufferStatusEXT");
    if (!genfb || !bindfb || !genrb || !bindrb || !rbstore || !fbrb || !status) { printf("BAD a framebuffer function is NULL\n"); return 1; }
    if (SDL_GL_GetProcAddress("glNotARealFunctionDAISY") || SDL_GL_GetProcAddress("glSpecializeShader"))
        printf("BAD a function the Mac's OpenGL lacks was handed out\n");
    GLuint fb = 0, rb = 0;
    genfb(1, &fb); bindfb(GL_FRAMEBUFFER_EXT, fb);
    genrb(1, &rb); bindrb(GL_RENDERBUFFER_EXT, rb); rbstore(GL_RENDERBUFFER_EXT, GL_RGBA8, 64, 64);
    fbrb(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_RENDERBUFFER_EXT, rb);
    if (status(GL_FRAMEBUFFER_EXT) != GL_FRAMEBUFFER_COMPLETE_EXT) printf("BAD framebuffer incomplete\n");
    glViewport(0, 0, 64, 64);
    clearcolor_t cc = (clearcolor_t)glXGetProcAddressARB((const GLubyte *)"glClearColor");
    if (!cc) { printf("BAD glXGetProcAddressARB(glClearColor) is NULL\n"); return 1; }
    cc(0.2f, 0.4f, 0.6f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glColor3f(1.0f, 0.0f, 0.0f);
    glBegin(GL_TRIANGLES); glVertex2f(-0.5f, -0.8f); glVertex2f(0.5f, -0.8f); glVertex2f(0.0f, 0.2f); glEnd();
    glFinish();
    unsigned char bg[4] = {0}, tri[4] = {0};
    glReadPixels(2, 60, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bg);
    glReadPixels(32, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, tri);
    printf("glReadPixels (2,60) %02x%02x%02x%02x, (32,16) %02x%02x%02x%02x, glGetError %x\n",
           bg[0], bg[1], bg[2], bg[3], tri[0], tri[1], tri[2], tri[3], glGetError());
    if (bg[0] != 0x33 || bg[1] != 0x66 || bg[2] != 0x99) printf("BAD clear colour\n");
    if (tri[0] != 0xff || tri[1] != 0 || tri[2] != 0) printf("BAD triangle colour\n");
    SDL_GL_DeleteContext(ctx); SDL_DestroyWindow(w); SDL_Quit();
    printf("done\n");
    return 42;
}
