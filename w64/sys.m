/* Sound out, sockets, shell folders, random numbers and other small Windows services for 64-bit programs. */
#include "w64.h"
#include <TargetConditionals.h>
#if TARGET_OS_IOS
#import <Foundation/Foundation.h>
#else
#import <Cocoa/Cocoa.h>
#endif
#import <AudioToolbox/AudioToolbox.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
const char *w64_cmdline(void); int w64_hpath(const char *, char *, int); int w64_wide(const uint16_t *, char *, int);
static void n2w(const char *s, uint16_t *o, int n) { int i = 0; for (; s[i] && i < n - 1; i++) o[i] = (uint8_t)s[i]; o[i] = 0; }
/* ---- waveOut on Core Audio */
typedef struct { AudioQueueRef q; uint64_t cb, inst; uint32_t mode, rate, al; } wout;
/* WOM_OPEN 0x3bb, WOM_CLOSE 0x3bc, WOM_DONE 0x3bd, reported the way the program opened the device: its callback
   function, its event, or the same numbers (MM_WOM_*) posted to its window or thread with the handle and the header */
static void wout_note(wout *o, uint32_t msg, uint8_t *h) {
    void *w64_proc_or_missing(const char *, const char *);
    if (o->mode == 0x30000) ((WINAPI64 void (*)(void *, uint32_t, uint64_t, uint64_t, uint64_t))A64_FN(o->cb))(o, msg, o->inst, (uint64_t)h, 0);
    else if (o->mode == 0x50000) ((WINAPI64 int (*)(uint64_t))w64_proc_or_missing("KERNEL32.dll", "SetEvent"))(o->cb);
    else if (o->mode == 0x10000 || o->mode == 0x20000)
        ((WINAPI64 int (*)(uint64_t, uint32_t, uint64_t, int64_t))w64_proc_or_missing("user32.dll", o->mode == 0x10000 ? "PostMessageW" : "PostThreadMessageW"))(o->cb, msg, (uint64_t)o, (int64_t)h); }
static void wdone(void *u, AudioQueueRef q, AudioQueueBufferRef b) { wout *o = u; w64_thread_attach(); uint8_t *h = b->mUserData; AudioQueueFreeBuffer(q, b); uint32_t f; memcpy(&f, h + 24, 4); f = (f & ~0x10u) | 1; memcpy(h + 24, &f, 4);
    wout_note(o, 0x3bd, h); }
#define WM(n, r, ...) W64(winmm, n, r, __VA_ARGS__)
WM(waveOutOpen, uint32_t, wout **o, uint32_t dev, const uint16_t *f, uint64_t cb, uint64_t inst, uint32_t fl) {
    uint32_t tag = f[0], ch = f[1], rate = *(uint32_t *)(f + 2), al = f[6], bits = f[7]; if (tag == 0xfffe) tag = f[12]; if (tag != 1 && tag != 3) return 32; AudioStreamBasicDescription d = {rate, kAudioFormatLinearPCM, (tag == 3 ? kAudioFormatFlagIsFloat : bits > 8 ? kAudioFormatFlagIsSignedInteger : 0) | kAudioFormatFlagIsPacked, al, 1, al, ch, bits, 0}; if (fl & 1) return 0;
    wout *w = calloc(1, sizeof *w); w->cb = cb; w->inst = inst; w->mode = fl & 0x70000; w->rate = rate; w->al = al; if (AudioQueueNewOutput(&d, wdone, w, NULL, NULL, 0, &w->q)) { free(w); return 32; } AudioQueueStart(w->q, NULL); *o = w; fprintf(stderr, "winmm: sound out %u Hz, %u channels, %u bits\n", rate, ch, bits); wout_note(w, 0x3bb, NULL); return 0; }
WM(waveOutPrepareHeader, uint32_t, void *o, uint8_t *h, uint32_t n) { h[24] |= 2; return 0; }
WM(waveOutUnprepareHeader, uint32_t, void *o, uint8_t *h, uint32_t n) { if (h[24] & 0x10) return 33; h[24] &= ~2; return 0; }
static uint64_t g_sound; static int g_loud;
WM(waveOutWrite, uint32_t, wout *o, uint8_t *h, uint32_t n) { void *p = *(void **)h; uint32_t len; memcpy(&len, h + 8, 4); AudioQueueBufferRef b; if (AudioQueueAllocateBuffer(o->q, len, &b)) return 7; memcpy(b->mAudioData, p, len); b->mAudioDataByteSize = len; b->mUserData = h; h[24] = (h[24] | 0x10) & ~1; g_sound += len; if (!g_loud) for (uint32_t i = 0; i < len; i++) if (((uint8_t *)p)[i]) { g_loud = 1; fprintf(stderr, "winmm: first audible sample after %llu bytes\n", g_sound); break; } return AudioQueueEnqueueBuffer(o->q, b, 0, NULL) ? 1 : 0; }
WM(waveOutReset, uint32_t, wout *o) { AudioQueueReset(o->q); return 0; }
WM(waveOutClose, uint32_t, wout *o) { AudioQueueDispose(o->q, true); wout_note(o, 0x3bc, NULL); free(o); return 0; }
WM(waveOutGetNumDevs, uint32_t, void) { return 1; }
WM(waveOutGetDevCapsW, uint32_t, uint64_t d, uint8_t *o, uint32_t n) { uint8_t c[132] = {0}; n2w("Mac sound", (uint16_t *)(c + 8), 32); uint32_t f = 0xfffff; memcpy(c + 72, &f, 4); c[76] = 2; memcpy(o, c, n < 132 ? n : 132); return 0; }
WM(waveOutGetErrorTextW, uint32_t, uint32_t e, uint16_t *o, uint32_t n) { n2w("sound error", o, n); return 0; }
/* ---- waveIn on Core Audio: the program's buffers (WAVEHDR) are filled in the order it added them. Each one gets a
   queue buffer of its own length; when Core Audio has filled it, the bytes go into the program's buffer, which is
   marked done (WHDR_DONE, no longer WHDR_INQUEUE) and reported as Windows does: WIM_DATA to a callback function, or
   the program's event set. Device 0 is the Mac's default input; there is none when the Mac has no input device. */
typedef struct { AudioQueueRef q; uint64_t cb, inst; uint32_t mode, rate, al; int run; pthread_mutex_t m; uint8_t *pend[256]; int np; } win_;
static void win_note(win_ *o, uint32_t msg, uint8_t *h) {
    if (o->mode == 0x30000) ((WINAPI64 void (*)(void *, uint32_t, uint64_t, uint64_t, uint64_t))A64_FN(o->cb))(o, msg, o->inst, (uint64_t)h, 0);
    else if (o->mode == 0x50000) { void *w64_proc_or_missing(const char *, const char *); ((WINAPI64 int (*)(uint64_t))w64_proc_or_missing("KERNEL32.dll", "SetEvent"))(o->cb); }
    /* CALLBACK_WINDOW and CALLBACK_THREAD: MM_WIM_OPEN/CLOSE/DATA (the same numbers) posted with the handle and the
       header; a program that records this way waited for WIM_DATA forever */
    else if (o->mode == 0x10000 || o->mode == 0x20000) { void *w64_proc_or_missing(const char *, const char *);
        ((WINAPI64 int (*)(uint64_t, uint32_t, uint64_t, int64_t))w64_proc_or_missing("user32.dll", o->mode == 0x10000 ? "PostMessageW" : "PostThreadMessageW"))(o->cb, msg, (uint64_t)o, (int64_t)h); } }
static void win_finish(win_ *o, uint8_t *h, const void *d, uint32_t n) {   /* one program buffer back to it, n bytes recorded */
    uint32_t cap; memcpy(&cap, h + 8, 4); if (n > cap) n = cap; void *p; memcpy(&p, h, 8); if (n && d) memcpy(p, d, n);
    memcpy(h + 12, &n, 4); uint32_t f; memcpy(&f, h + 24, 4); f = (f & ~0x10u) | 1; memcpy(h + 24, &f, 4); win_note(o, 0x3c0, h); }
static void win_cb(void *u, AudioQueueRef q, AudioQueueBufferRef b, const AudioTimeStamp *t, UInt32 np, const AudioStreamPacketDescription *pd) {
    win_ *o = u; w64_thread_attach(); uint8_t *h = b->mUserData;
    pthread_mutex_lock(&o->m); int k = 0; while (k < o->np && o->pend[k] != h) k++;
    int mine = k < o->np; if (mine) { memmove(o->pend + k, o->pend + k + 1, (o->np - k - 1) * sizeof *o->pend); o->np--; }
    pthread_mutex_unlock(&o->m);
    if (mine) win_finish(o, h, b->mAudioData, b->mAudioDataByteSize);
    AudioQueueFreeBuffer(q, b); }
#if TARGET_OS_IOS
static int have_input(void) { return 0; }   /* no capture device is offered on iOS/iPadOS (it would need the microphone permission) */
#else
static int have_input(void) {
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioDeviceID d = 0; UInt32 n = sizeof d; return !AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &n, &d) && d != 0; }
#endif
WM(waveInGetNumDevs, uint32_t, void) { return have_input() ? 1 : 0; }
WM(waveInGetDevCapsW, uint32_t, uint64_t d, uint8_t *o, uint32_t n) { if (!have_input() || (d != 0 && d != 0xffffffffu)) return 2; uint8_t c[80] = {0}; n2w("Mac microphone", (uint16_t *)(c + 8), 32); uint32_t f = 0xfffff; memcpy(c + 72, &f, 4); c[76] = 2; memcpy(o, c, n < 80 ? n : 80); return 0; }
WM(waveInGetDevCapsA, uint32_t, uint64_t d, uint8_t *o, uint32_t n) { if (!have_input() || (d != 0 && d != 0xffffffffu)) return 2; uint8_t c[48] = {0}; strcpy((char *)c + 8, "Mac microphone"); uint32_t f = 0xfffff; memcpy(c + 40, &f, 4); c[44] = 2; memcpy(o, c, n < 48 ? n : 48); return 0; }
WM(waveInOpen, uint32_t, win_ **o, uint32_t dev, const uint16_t *f, uint64_t cb, uint64_t inst, uint32_t fl) {
    if (!have_input() || (dev != 0 && dev != 0xffffffffu)) return 2;   /* MMSYSERR_BADDEVICEID */
    uint32_t tag = f[0], ch = f[1], rate = *(uint32_t *)(f + 2), al = f[6], bits = f[7]; if (tag == 0xfffe) tag = f[12]; if (tag != 1 && tag != 3) return 32;
    AudioStreamBasicDescription d = {rate, kAudioFormatLinearPCM, (tag == 3 ? kAudioFormatFlagIsFloat : bits > 8 ? kAudioFormatFlagIsSignedInteger : 0) | kAudioFormatFlagIsPacked, al, 1, al, ch, bits, 0};
    if (fl & 1) return 0;   /* WAVE_FORMAT_QUERY */
    win_ *w = calloc(1, sizeof *w); w->cb = cb; w->inst = inst; w->mode = fl & 0x70000; w->rate = rate; w->al = al; pthread_mutex_init(&w->m, 0);
    if (AudioQueueNewInput(&d, win_cb, w, NULL, NULL, 0, &w->q)) { free(w); return 32; }
    *o = w; fprintf(stderr, "winmm: sound in %u Hz, %u channels, %u bits\n", rate, ch, bits); win_note(w, 0x3be, NULL); return 0; }
WM(waveInPrepareHeader, uint32_t, win_ *o, uint8_t *h, uint32_t n) { if (!o) return 5; h[24] |= 2; return 0; }
WM(waveInUnprepareHeader, uint32_t, win_ *o, uint8_t *h, uint32_t n) { if (!o) return 5; if (h[24] & 0x10) return 33; h[24] &= ~2; return 0; }
WM(waveInAddBuffer, uint32_t, win_ *o, uint8_t *h, uint32_t n) {
    if (!o) return 5; if (!(h[24] & 2)) return 34;   /* WAVERR_UNPREPARED */
    uint32_t len; memcpy(&len, h + 8, 4); AudioQueueBufferRef b; if (!len || AudioQueueAllocateBuffer(o->q, len, &b)) return 7;
    b->mUserData = h; uint32_t z = 0; memcpy(h + 12, &z, 4); h[24] = (h[24] | 0x10) & ~1;
    pthread_mutex_lock(&o->m); int full = o->np >= 256; if (!full) o->pend[o->np++] = h; pthread_mutex_unlock(&o->m);
    if (full || AudioQueueEnqueueBuffer(o->q, b, 0, NULL)) { AudioQueueFreeBuffer(o->q, b); h[24] &= ~0x10; return 7; }
    return 0; }
WM(waveInStart, uint32_t, win_ *o) { if (!o) return 5; o->run = 1; return AudioQueueStart(o->q, NULL) ? 1 : 0; }
WM(waveInStop, uint32_t, win_ *o) { if (!o) return 5; o->run = 0; AudioQueuePause(o->q); return 0; }
/* waveInReset: recording stops and every buffer still waiting goes back to the program, marked done, with what it holds */
WM(waveInReset, uint32_t, win_ *o) {
    if (!o) return 5; o->run = 0; AudioQueueStop(o->q, true);
    for (;;) { pthread_mutex_lock(&o->m); uint8_t *h = o->np ? o->pend[0] : NULL; if (h) { memmove(o->pend, o->pend + 1, (o->np - 1) * sizeof *o->pend); o->np--; } pthread_mutex_unlock(&o->m);
               if (!h) break; win_finish(o, h, NULL, 0); }
    return 0; }
WM(waveInClose, uint32_t, win_ *o) { if (!o) return 5; if (o->np) return 33; /* WAVERR_STILLPLAYING */ AudioQueueDispose(o->q, true); win_note(o, 0x3bf, NULL); pthread_mutex_destroy(&o->m); free(o); return 0; }
WM(waveInGetPosition, uint32_t, win_ *o, uint8_t *t, uint32_t n) {
    if (!o) return 5; if (!t || n < 8) return 11; AudioTimeStamp ts = {0}; double fr = 0;
    if (!AudioQueueGetCurrentTime(o->q, NULL, &ts, NULL) && (ts.mFlags & kAudioTimeStampSampleTimeValid) && ts.mSampleTime > 0) fr = ts.mSampleTime;
    uint32_t ty, v; memcpy(&ty, t, 4); if (ty == 2) v = (uint32_t)fr; else if (ty == 1 && o->rate) v = (uint32_t)(fr * 1000.0 / o->rate); else { ty = 4; v = (uint32_t)(fr * o->al); }
    memcpy(t, &ty, 4); memcpy(t + 4, &v, 4); return 0; }
/* the frames the queue has played (its own clock), in the unit asked: TIME_MS 1, TIME_SAMPLES 2, TIME_BYTES 4 (any
   other is answered in bytes, as Windows answers a unit it does not keep) */
WM(waveOutGetPosition, uint32_t, wout *o, uint8_t *t, uint32_t n) {
    if (!o) return 5; if (!t || n < 8) return 11;
    AudioTimeStamp ts = {0}; double fr = 0;
    if (!AudioQueueGetCurrentTime(o->q, NULL, &ts, NULL) && (ts.mFlags & kAudioTimeStampSampleTimeValid) && ts.mSampleTime > 0) fr = ts.mSampleTime;
    uint32_t ty, v; memcpy(&ty, t, 4);
    if (ty == 2) v = (uint32_t)fr; else if (ty == 1 && o->rate) v = (uint32_t)(fr * 1000.0 / o->rate); else { ty = 4; v = (uint32_t)(fr * o->al); }
    memcpy(t, &ty, 4); memcpy(t + 4, &v, 4); return 0; }
WM(waveOutMessage, uint32_t, uint64_t d, uint32_t m, uint64_t a, uint64_t b) { return 8; }   /* MMSYSERR_NOTSUPPORTED */
WM(waveInMessage, uint32_t, uint64_t d, uint32_t m, uint64_t a, uint64_t b) { return 8; }
WM(timeBeginPeriod, uint32_t, uint32_t p) { return 0; }
WM(timeEndPeriod, uint32_t, uint32_t p) { return 0; }
WM(timeGetTime, uint32_t, void) { return (uint32_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000); }
/* ---- sockets: start-up and byte order only; there is no network yet, and calls say so */
/* ---- random numbers, shell, COM not present, version, registry */
W64(advapi32, SystemFunction036, uint8_t, void *p, uint32_t n) { arc4random_buf(p, n); return 1; }
W64(advapi32, CryptAcquireContextA, int, void **h, void *a, void *b, uint32_t t, uint32_t f) { *h = (void *)1; return 1; }
W64(advapi32, CryptGenRandom, int, void *h, uint32_t n, void *p) { arc4random_buf(p, n); return 1; }
W64(advapi32, CryptReleaseContext, int, void *h, uint32_t f) { return 1; }
W64(bcrypt, BCryptGenRandom, uint32_t, void *h, void *p, uint32_t n, uint32_t f) { arc4random_buf(p, n); return 0; }
static void appdata(void) { char p[1024]; if (w64_hpath("C:\\daisy\\AppData", p, 1024)) mkdir(p, 0755); }
W64(shell32, SHGetFolderPathA, uint32_t, void *w, int id, void *t, uint32_t f, char *o) { appdata(); strcpy(o, "C:\\daisy\\AppData"); return 0; }
#define APPDATA "C:\\daisy\\AppData"
W64(shell32, SHGetFolderPathW, uint32_t, void *w, int id, void *t, uint32_t f, uint16_t *o) { appdata(); n2w(APPDATA, o, 260); return 0; }
W64(shell32, SHGetSpecialFolderPathW, int, void *w, uint16_t *o, int id, int mk) { return w_shell32_SHGetFolderPathW(w, id, 0, 0, o) == 0; }
W64(shell32, SHGetSpecialFolderPathA, int, void *w, char *o, int id, int mk) { return w_shell32_SHGetFolderPathA(w, id, 0, 0, o) == 0; }
W64(shell32, CommandLineToArgvW, uint16_t **, const uint16_t *c, int *n) { uint16_t **v = calloc(66, 8); int k = 0; while (*c && k < 64) { while (*c == ' ') c++; if (!*c) break; int q = 0; uint16_t *o = malloc(2 * 1024), *p = o; while (*c && (q || *c != ' ') && p - o < 1023) { if (*c == '"') q = !q; else *p++ = *c; c++; } *p = 0; v[k++] = o; } *n = k; return v; }
W64(shell32, DragAcceptFiles, void, void *w, int a) {}
W64(shlwapi, PathFileExistsW, int, const uint16_t *w) { char b[1024], p[1024]; int ok = w64_wide(w, b, 1024) && w64_hpath(b, p, 1024) && !access(p, F_OK); if (!ok) *(uint32_t *)(w64_teb() + 0x68) = 2; return ok; }
W64(shlwapi, PathIsDirectoryA, int, const char *w) { char p[1024]; struct stat s; return w64_hpath(w, p, 1024) && !stat(p, &s) && S_ISDIR(s.st_mode) ? 0x10 : 0; }
W64(ole32, CoInitializeEx, uint32_t, void *r, uint32_t f) { return 0; }
W64(ole32, CoUninitialize, void, void) {}
W64(ole32, CoTaskMemFree, void, void *p) { free(p); }
W64(ole32, PropVariantClear, uint32_t, void *p) { return 0; }
W64(ole32, CLSIDFromString, uint32_t, void *s, uint8_t *g) { memset(g, 0, 16); return 0x800401f3u; }
W64(setupapi, SetupDiGetClassDevsA, void *, void *g, void *e, void *w, uint32_t f) { return (void *)-1; }
W64(setupapi, SetupDiDestroyDeviceInfoList, int, void *h) { return 1; }
W64(setupapi, SetupDiEnumDeviceInterfaces, int, void *a, void *b, void *c, uint32_t i, void *d) { *(uint32_t *)(w64_teb() + 0x68) = 259; return 0; }
W64(setupapi, SetupDiEnumDeviceInfo, int, void *a, uint32_t i, void *d) { *(uint32_t *)(w64_teb() + 0x68) = 259; return 0; }
W64(discord_game_sdk, DiscordCreate, int, int v, void *p, void **o) { *o = 0; return 4; }
#define IM(n, r, ...) W64(imm32, n, r, __VA_ARGS__)
IM(ImmGetContext, void *, void *w) { return 0; }
IM(ImmReleaseContext, int, void *w, void *c) { return 1; }
IM(ImmAssociateContext, void *, void *w, void *c) { return 0; }
IM(ImmGetIMEFileNameA, uint32_t, void *k, char *o, uint32_t n) { if (n) *o = 0; return 0; }
W64(gdi32, GetDeviceGammaRamp, int, void *d, void *r) { return 0; }
W64(gdi32, SetDeviceGammaRamp, int, void *d, void *r) { return 0; }
W64(gdi32, GetICMProfileW, int, void *d, uint32_t *n, void *o) { return 0; }

static uint32_t c_nosec(void) { return 0x80090302u; }
static WINAPI64 uint32_t secfail(void) { return 0x80090305u; }
W64(Secur32, InitSecurityInterfaceA, void *, void) { static void *t[40]; if (!t[0]) { t[0] = (void *)1; for (int i = 1; i < 40; i++) t[i] = (void *)secfail; } return t; }
W64(Secur32, InitSecurityInterfaceW, void *, void) { return w_Secur32_InitSecurityInterfaceA(); }
W64(shlwapi, PathIsRelativeA, int, const char *p) { return !(p[0] && p[1] == ':') && p[0] != '\\'; }
W64(shlwapi, PathIsRelativeW, int, const uint16_t *p) { return !(p[0] && p[1] == ':') && p[0] != '\\'; }
W64(shlwapi, PathIsUNCW, int, const uint16_t *p) { return p[0] == '\\' && p[1] == '\\'; }
W64(shell32, SHGetKnownFolderPath, uint32_t, void *g, uint32_t f, void *t, uint16_t **o) { appdata(); *o = malloc(2048); n2w(APPDATA, *o, 1024); return 0; }
W64(shell32, ExtractIconW, void *, void *h, void *f, uint32_t i) { return 0; }
W64(shell32, ShellExecuteW, int64_t, void *w, void *o, void *f, void *p, void *d, int s) { return 2; }
W64(ole32, CoInitialize, uint32_t, void *r) { return 0; }
W64(ole32, OleInitialize, uint32_t, void *r) { return 0; }
W64(ole32, OleUninitialize, void, void) {}
W64(ole32, RegisterDragDrop, uint32_t, void *w, void *t) { return 0; }
W64(ole32, RevokeDragDrop, uint32_t, void *w) { return 0; }
/* a short buffer (PuTTY asks with none first, to learn the size) gets the size and ERROR_INSUFFICIENT_BUFFER */
static int user_short(void *o, uint32_t *n) { if (o && n && *n >= 7) return 0; if (n) *n = 7; *(uint32_t *)(w64_teb() + 0x68) = 122; return 1; }
W64(advapi32, GetUserNameA, int, char *o, uint32_t *n) { if (user_short(o, n)) return 0; strcpy(o, "Player"); *n = 7; return 1; }
W64(advapi32, GetUserNameW, int, uint16_t *o, uint32_t *n) { if (user_short(o, n)) return 0; n2w("Player", o, 7); *n = 7; return 1; }
W64(advapi32, OpenProcessToken, int, void *p, uint32_t a, void **t) { *t = (void *)1; return 1; }
W64(dbghelp, SymInitializeW, int, void *p, void *s, int i) { return 0; }
W64(dbghelp, SymSetOptions, uint32_t, uint32_t o) { return o; }
W64(winmm, timeGetDevCaps, uint32_t, uint32_t *o, uint32_t n) { o[0] = 1; o[1] = 1000000; return 0; }
W64(winmm, midiOutGetNumDevs, uint32_t, void) { return 0; }
