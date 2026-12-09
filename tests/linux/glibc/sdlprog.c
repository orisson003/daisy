/* An SDL2 program built for Linux against Debian's libsdl2-dev, run with its SDL calls answered by the Mac's SDL2
   (docs/LINUX.md section 6, linux/lx_bridge.c). It opens a window (hidden unless run with "show"), makes a renderer,
   clears to a colour, fills a rectangle, and reads pixels back with SDL_RenderReadPixels: the colour proves the
   narrow (Uint8) arguments arrived, the scale proves float arguments and float results through pointers, and an event
   watch proves a callback from the Mac's SDL into lifted code. SDL's own threads call back too: the audio callback
   (SDL_OpenAudioDevice, the callback inside SDL_AudioSpec) on SDL's audio thread and a timer on its timer thread, each
   given a guest thread with TLS by the layer (the callback uses errno and the stack guard, both TLS). SDL_SetError and
   SDL_Log are printf-like: the layer formats them with the program's own vsnprintf. With "scanf" it calls SDL_sscanf,
   a variadic call carried to the program's own sscanf; with "guid" a 16-byte structure by value both ways. BAD on a wrong value;
   "done", status 42. */
#include <errno.h>
#include <SDL.h>
#include <stdio.h>
#include <string.h>

static int watched;
static volatile int audio_calls, audio_bad, timer_calls;
static SDL_threadID audio_thread;
static int expect_len;      /* have.size: the bytes SDL said each call fills */
static void SDLCALL audio(void *userdata, Uint8 *stream, int len) {
    /* silence, and the facts that show the call is sane: our userdata, a stream, the size SDL promised */
    if (userdata != (void *)&audio_calls || !stream || len != expect_len) audio_bad++;
    SDL_memset(stream, 0, (size_t)len);
    errno = 0;                                   /* TLS: this thread's own errno */
    audio_thread = SDL_ThreadID();
    audio_calls++;
}
static Uint32 SDLCALL tick(Uint32 interval, void *param) {
    (*(volatile int *)param)++;
    return *(volatile int *)param < 5 ? interval : 0;
}
static int SDLCALL watch(void *userdata, SDL_Event *ev) {
    if (ev->type == SDL_USEREVENT && ev->user.code == 1234) (*(int *)userdata)++;
    return 0;
}

int main(int argc, char **argv) {
    int show = argc > 1 && !strcmp(argv[1], "show");
    if (argc > 1 && !strcmp(argv[1], "scanf")) {   /* variadic: carried to the program's own sscanf (elf2mac LIBC_SAME) */
        int v = 0, w = 0; char s[8] = {0}; int n = SDL_sscanf("5 7 ab", "%d %d %7s", &v, &w, s);
        if (n != 3 || v != 5 || w != 7 || strcmp(s, "ab")) { printf("BAD scanf %d %d %d %s\n", n, v, w, s); return 1; }
        printf("scanf ok\ndone\n"); return 42;
    }
    if (argc > 1 && !strcmp(argv[1], "guid")) {   /* a 16-byte structure by value, in and out (elf2mac struct_layouts) */
        SDL_JoystickGUID g; memset(&g, 0, sizeof g); g.data[0] = 0x03; g.data[15] = 0xab; char t[40] = {0};
        SDL_JoystickGetGUIDString(g, t, sizeof t);
        SDL_JoystickGUID b = SDL_JoystickGetGUIDFromString(t);
        if (strcmp(t, "030000000000000000000000000000ab") || memcmp(&b, &g, sizeof g)) { printf("BAD guid %s\n", t); return 1; }
        printf("guid ok\ndone\n"); return 42;
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) { printf("BAD SDL_Init: %s\n", SDL_GetError()); return 1; }
    SDL_version v; SDL_GetVersion(&v);
    printf("SDL %d.%d.%d\n", v.major, v.minor, v.patch);
    SDL_Window *w = SDL_CreateWindow("DAISY Linux SDL2", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 320, 200,
                                     show ? SDL_WINDOW_SHOWN : SDL_WINDOW_HIDDEN);
    if (!w) { printf("BAD SDL_CreateWindow: %s\n", SDL_GetError()); return 1; }
    int ww = 0, wh = 0; SDL_GetWindowSize(w, &ww, &wh);
    if (ww != 320 || wh != 200) printf("BAD window size %dx%d\n", ww, wh);
    SDL_Renderer *r = SDL_CreateRenderer(w, -1, 0);
    if (!r) { printf("BAD SDL_CreateRenderer: %s\n", SDL_GetError()); return 1; }
    SDL_RendererInfo ri; SDL_GetRendererInfo(r, &ri);
    printf("renderer %s\n", ri.name);
    SDL_RenderSetScale(r, 2.0f, 0.5f);
    float sx = 0, sy = 0; SDL_RenderGetScale(r, &sx, &sy);
    if (sx != 2.0f || sy != 0.5f) printf("BAD scale %g %g\n", sx, sy);
    SDL_RenderSetScale(r, 1.0f, 1.0f);
    SDL_SetRenderDrawColor(r, 0x20, 0x80, 0xc0, 0xff);
    SDL_RenderClear(r);
    SDL_SetRenderDrawColor(r, 0xff, 0x10, 0x00, 0xff);
    SDL_Rect box = {100, 50, 40, 30}; SDL_RenderFillRect(r, &box);
    Uint32 bg = 0, fg = 0; SDL_Rect p0 = {5, 5, 1, 1}, p1 = {110, 60, 1, 1};
    if (SDL_RenderReadPixels(r, &p0, SDL_PIXELFORMAT_ARGB8888, &bg, 4)) printf("BAD read: %s\n", SDL_GetError());
    SDL_RenderReadPixels(r, &p1, SDL_PIXELFORMAT_ARGB8888, &fg, 4);
    printf("pixel (5,5) %08x, pixel (110,60) %08x\n", bg, fg);
    if (bg != 0xff2080c0u) printf("BAD clear colour\n");
    if (fg != 0xffff1000u) printf("BAD rectangle colour\n");
    SDL_RenderPresent(r);
    SDL_AddEventWatch(watch, &watched);
    SDL_Event ev; memset(&ev, 0, sizeof ev); ev.type = SDL_USEREVENT; ev.user.code = 1234;
    SDL_PushEvent(&ev);
    while (SDL_PollEvent(&ev)) {}
    if (watched != 1) printf("BAD event watch ran %d times\n", watched);
    printf("event watch ran %d time(s)\n", watched);
    /* printf-like calls, formatted by the program's own vsnprintf */
    if (SDL_SetError("code %d, %s, %.2f, %lx", 42, "text", 2.5, 0xbeefUL) != -1) printf("BAD SDL_SetError result\n");
    printf("SDL_GetError: %s\n", SDL_GetError());
    if (strcmp(SDL_GetError(), "code 42, text, 2.50, beef")) printf("BAD formatted error\n");
    SDL_Log("SDL_Log from Linux: %d %s", 7, "ok");
    /* SDL's audio thread: 48 kHz stereo float, 512 frames a call (4096 bytes), silence */
    if (SDL_InitSubSystem(SDL_INIT_AUDIO | SDL_INIT_TIMER)) printf("BAD audio init: %s\n", SDL_GetError());
    SDL_AudioSpec want, have; SDL_zero(want);
    want.freq = 48000; want.format = AUDIO_F32SYS; want.channels = 2; want.samples = 512; want.callback = audio; want.userdata = (void *)&audio_calls;
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!dev) printf("BAD SDL_OpenAudioDevice: %s\n", SDL_GetError());
    else {
        printf("audio: %d Hz, %d channels, %d frames, %u bytes a call\n", have.freq, have.channels, have.samples, have.size);
        expect_len = (int)have.size;
        SDL_PauseAudioDevice(dev, 0);
        volatile int ticks = 0; SDL_TimerID tm = SDL_AddTimer(20, tick, (void *)&ticks);
        SDL_Delay(400);
        SDL_PauseAudioDevice(dev, 1); SDL_CloseAudioDevice(dev);
        printf("audio callback ran %d times (on a thread %s the main one), %d bad; timer ran %d times\n", audio_calls,
               audio_thread && audio_thread != SDL_ThreadID() ? "other than" : "SAME AS", audio_bad, ticks);
        if (audio_calls < 5 || audio_bad || !audio_thread || audio_thread == SDL_ThreadID()) printf("BAD audio callback\n");
        if (ticks != 5) printf("BAD timer callback\n");
        (void)tm;
    }
    if (show) SDL_Delay(1500);
    SDL_DelEventWatch(watch, &watched);
    SDL_DestroyRenderer(r); SDL_DestroyWindow(w); SDL_Quit();
    printf("done\n");
    return 42;
}
