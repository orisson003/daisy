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
typedef struct { AudioQueueRef q; uint64_t cb, inst; uint32_t mode; } wout;
static void wdone(void *u, AudioQueueRef q, AudioQueueBufferRef b) { wout *o = u; w64_thread_attach(); uint8_t *h = b->mUserData; AudioQueueFreeBuffer(q, b); uint32_t f; memcpy(&f, h + 24, 4); f = (f & ~0x10u) | 1; memcpy(h + 24, &f, 4);
    if (o->mode == 0x30000) ((WINAPI64 void (*)(void *, uint32_t, uint64_t, uint64_t, uint64_t))A64_FN(o->cb))(o, 0x3bd, o->inst, (uint64_t)h, 0); else if (o->mode == 0x50000) { void *w64_proc_or_missing(const char *, const char *); ((WINAPI64 int (*)(uint64_t))w64_proc_or_missing("KERNEL32.dll", "SetEvent"))(o->cb); } }
#define WM(n, r, ...) W64(winmm, n, r, __VA_ARGS__)
WM(waveOutOpen, uint32_t, wout **o, uint32_t dev, const uint16_t *f, uint64_t cb, uint64_t inst, uint32_t fl) {
    uint32_t tag = f[0], ch = f[1], rate = *(uint32_t *)(f + 2), al = f[6], bits = f[7]; if (tag == 0xfffe) tag = f[12]; if (tag != 1 && tag != 3) return 32; AudioStreamBasicDescription d = {rate, kAudioFormatLinearPCM, (tag == 3 ? kAudioFormatFlagIsFloat : bits > 8 ? kAudioFormatFlagIsSignedInteger : 0) | kAudioFormatFlagIsPacked, al, 1, al, ch, bits, 0}; if (fl & 1) return 0;
    wout *w = calloc(1, sizeof *w); w->cb = cb; w->inst = inst; w->mode = fl & 0x70000; if (AudioQueueNewOutput(&d, wdone, w, NULL, NULL, 0, &w->q)) { free(w); return 32; } AudioQueueStart(w->q, NULL); *o = w; fprintf(stderr, "winmm: sound out %u Hz, %u channels, %u bits\n", rate, ch, bits); if (w->mode == 0x30000) ((WINAPI64 void (*)(void *, uint32_t, uint64_t, uint64_t, uint64_t))cb)(w, 0x3bb, inst, 0, 0); return 0; }
WM(waveOutPrepareHeader, uint32_t, void *o, uint8_t *h, uint32_t n) { h[24] |= 2; return 0; }
WM(waveOutUnprepareHeader, uint32_t, void *o, uint8_t *h, uint32_t n) { if (h[24] & 0x10) return 33; h[24] &= ~2; return 0; }
static uint64_t g_sound; static int g_loud;
WM(waveOutWrite, uint32_t, wout *o, uint8_t *h, uint32_t n) { void *p = *(void **)h; uint32_t len; memcpy(&len, h + 8, 4); AudioQueueBufferRef b; if (AudioQueueAllocateBuffer(o->q, len, &b)) return 7; memcpy(b->mAudioData, p, len); b->mAudioDataByteSize = len; b->mUserData = h; h[24] = (h[24] | 0x10) & ~1; g_sound += len; if (!g_loud) for (uint32_t i = 0; i < len; i++) if (((uint8_t *)p)[i]) { g_loud = 1; fprintf(stderr, "winmm: first audible sample after %llu bytes\n", g_sound); break; } return AudioQueueEnqueueBuffer(o->q, b, 0, NULL) ? 1 : 0; }
WM(waveOutReset, uint32_t, wout *o) { AudioQueueReset(o->q); return 0; }
WM(waveOutClose, uint32_t, wout *o) { AudioQueueDispose(o->q, true); free(o); return 0; }
WM(waveOutGetNumDevs, uint32_t, void) { return 1; }
WM(waveOutGetDevCapsW, uint32_t, uint64_t d, uint8_t *o, uint32_t n) { uint8_t c[132] = {0}; n2w("Mac sound", (uint16_t *)(c + 8), 32); uint32_t f = 0xfffff; memcpy(c + 72, &f, 4); c[76] = 2; memcpy(o, c, n < 132 ? n : 132); return 0; }
WM(waveOutGetErrorTextW, uint32_t, uint32_t e, uint16_t *o, uint32_t n) { n2w("sound error", o, n); return 0; }
WM(waveInGetNumDevs, uint32_t, void) { return 0; }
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
W64(shell32, SHGetFolderPathW, uint32_t, void *w, int id, void *t, uint32_t f, uint16_t *o) { appdata(); n2w("C:\\daisy\\AppData", o, 260); return 0; }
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
W64(shell32, SHGetKnownFolderPath, uint32_t, void *g, uint32_t f, void *t, uint16_t **o) { appdata(); *o = malloc(64); n2w("C:\\daisy\\AppData", *o, 32); return 0; }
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
W64(advapi32, RegCreateKeyExW, int, void *k, void *n, uint32_t r, void *c, uint32_t o, uint32_t s, void *a, void **h, void *d) { return 5; }
W64(dbghelp, SymInitializeW, int, void *p, void *s, int i) { return 0; }
W64(dbghelp, SymSetOptions, uint32_t, uint32_t o) { return o; }
W64(winmm, timeGetDevCaps, uint32_t, uint32_t *o, uint32_t n) { o[0] = 1; o[1] = 1000000; return 0; }
W64(winmm, midiOutGetNumDevs, uint32_t, void) { return 0; }
W64(iphlpapi, GetAdaptersAddresses, uint32_t, uint32_t f, uint32_t g, void *r, void *a, uint32_t *n) { return 232; }
