/* Controllers (XInput on GameController) and game sound (WASAPI, XAudio2 2.7-2.9, X3DAudio on Core Audio). No ARC. */
#include "w64.h"
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#include <TargetConditionals.h>
#if !TARGET_OS_IOS
#import <AppKit/AppKit.h>   /* the Dock tile (taskbar progress) */
#endif
#include <AudioToolbox/AudioToolbox.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#define H WINAPI64
void *w64_native_fn(const char *, const char *); void w64_thread_attach(void); int w64_trace_on(void);
static void sig(void *ev) { static H int (*f)(void *); if (!f) f = w64_native_fn("KERNEL32.dll", "SetEvent"); if (ev) f(ev); }
static void *cotask(size_t n) { static H void *(*f)(uint64_t); if (!f) f = w64_native_fn("ole32.dll", "CoTaskMemAlloc"); return f ? f(n) : malloc(n); }
static H uint32_t s_ok(void) { return 0; }
static H uint32_t s_notimpl(void) { return 0x80004001u; }
#define F(x) ((void *)(x))
#define SND(x) do { static int v = -1; if (v < 0) v = getenv("W64_SND") != 0; if (v) fprintf(stderr, "snd " x "\n"); } while (0)
/* ---------------------------------------------------------------- controllers */
typedef struct { uint16_t b; uint8_t lt, rt; int16_t lx, ly, rx, ry; } __attribute__((packed)) xpad;
static int16_t ax(float v) { return v <= -1 ? -32768 : v >= 1 ? 32767 : (int16_t)(v * 32767); }
static uint32_t xstate(uint32_t i, uint32_t *pkt, xpad *o, int guide) {
    if (i > 3) return 160; @autoreleasepool { NSArray *a = [GCController controllers]; GCExtendedGamepad *g = nil; uint32_t k = 0;
        for (GCController *c in a) if (c.extendedGamepad && k++ == i) { g = c.extendedGamepad; break; }
        if (!g) return 1167; static xpad last[4]; static uint32_t n[4]; xpad p; memset(&p, 0, sizeof p);
        p.b = (g.dpad.up.pressed ? 1 : 0) | (g.dpad.down.pressed ? 2 : 0) | (g.dpad.left.pressed ? 4 : 0) | (g.dpad.right.pressed ? 8 : 0) | (g.buttonMenu.pressed ? 16 : 0) | (g.buttonOptions.pressed ? 32 : 0) | (g.leftThumbstickButton.pressed ? 64 : 0) | (g.rightThumbstickButton.pressed ? 128 : 0)
            | (g.leftShoulder.pressed ? 0x100 : 0) | (g.rightShoulder.pressed ? 0x200 : 0) | (g.buttonA.pressed ? 0x1000 : 0) | (g.buttonB.pressed ? 0x2000 : 0) | (g.buttonX.pressed ? 0x4000 : 0) | (g.buttonY.pressed ? 0x8000 : 0);
        if (guide && g.buttonHome.pressed) p.b |= 0x400;
        p.lt = g.leftTrigger.value * 255; p.rt = g.rightTrigger.value * 255; p.lx = ax(g.leftThumbstick.xAxis.value); p.ly = ax(g.leftThumbstick.yAxis.value); p.rx = ax(g.rightThumbstick.xAxis.value); p.ry = ax(g.rightThumbstick.yAxis.value);
        if (memcmp(&p, &last[i], sizeof p)) { last[i] = p; n[i]++; } if (pkt) *pkt = n[i]; if (o) *o = p; return 0; } }
#define XI(D) \
W64(D, XInputGetState, uint32_t, uint32_t i, uint8_t *s) { return xstate(i, (uint32_t *)s, (xpad *)(s + 4), 0); } \
W64(D, XInputSetState, uint32_t, uint32_t i, void *v) { return xstate(i, 0, 0, 0); } \
W64(D, XInputGetCapabilities, uint32_t, uint32_t i, uint32_t f, uint8_t *c) { uint32_t r = xstate(i, 0, 0, 0); if (r) return r; memset(c, 0, 20); c[0] = 1; c[1] = 1; memset(c + 4, 0xff, 16); c[4] = 0xff; c[5] = 0xf3; return 0; } \
W64(D, XInputEnable, void, int on) { } \
W64(D, XInputGetDSoundAudioDeviceGuids, uint32_t, uint32_t i, uint8_t *a, uint8_t *b) { memset(a, 0, 16); memset(b, 0, 16); return xstate(i, 0, 0, 0); } \
W64(D, XInputGetBatteryInformation, uint32_t, uint32_t i, uint8_t t, uint8_t *b) { b[0] = 1; b[1] = 3; return xstate(i, 0, 0, 0); } \
W64(D, XInputGetKeystroke, uint32_t, uint32_t i, uint32_t r, void *k) { return i < 4 && xstate(i, 0, 0, 0) ? 1167 : 4306; } \
static H uint32_t xex_##D(uint32_t i, uint8_t *s) { return xstate(i, (uint32_t *)s, (xpad *)(s + 4), 1); } \
__attribute__((used, section("__DATA,w64nat"))) static const w64_native rx2_##D = {#D ".dll", "#2", (void *)w_##D##_XInputGetState}; \
__attribute__((used, section("__DATA,w64nat"))) static const w64_native rx3_##D = {#D ".dll", "#3", (void *)w_##D##_XInputSetState}; \
__attribute__((used, section("__DATA,w64nat"))) static const w64_native rx4_##D = {#D ".dll", "#4", (void *)w_##D##_XInputGetCapabilities}; \
__attribute__((used, section("__DATA,w64nat"))) static const w64_native rx5_##D = {#D ".dll", "#5", (void *)w_##D##_XInputEnable}; \
__attribute__((used, section("__DATA,w64nat"))) static const w64_native rex_##D = {#D ".dll", "#100", (void *)xex_##D};
XI(XINPUT1_1) XI(XINPUT1_2) XI(XINPUT1_3) XI(XINPUT1_4) XI(XINPUT9_1_0)
/* ---------------------------------------------------------------- WASAPI */
typedef struct com { void **vt; int ref; struct com *a; } com;
static H uint32_t c_add(com *c) { return __sync_add_and_fetch(&c->ref, 1); }
static H uint32_t c_rel(com *c) { int r = __sync_sub_and_fetch(&c->ref, 1); return r; }   /* sound objects are few and stay until exit */
static H uint32_t c_qi(com *c, const uint32_t *i, void **o) { if (!o) return 0x80004003u; *o = c; c_add(c); return 0; }
static com *mk(void **vt, size_t n) { com *c = calloc(1, n); c->vt = vt; c->ref = 1; return c; }
#define UNK F(c_qi), F(c_add), F(c_rel)
typedef struct { com c; com ren, clk, vol, svol; AudioQueueRef q; uint32_t al, rate, ch, frames, per; uint8_t *ring; uint32_t rd, fill; uint64_t played; void *ev; int run, shared_ev; pthread_mutex_t m; float v; int32_t mute; int held; uint8_t *tmp; int bits, silence; int cap; com capc; } acl;
#define OF(p, f) ((acl *)((char *)(p) - __builtin_offsetof(acl, f)))
static void wcb(void *u, AudioQueueRef q, AudioQueueBufferRef b) { acl *a = u; w64_thread_attach(); pthread_mutex_lock(&a->m); uint32_t want = a->per, got = a->run ? (a->fill < want ? a->fill : want) : 0; uint8_t *d = b->mAudioData;
    for (uint32_t k = 0; k < got;) { uint32_t n = got - k, e = a->frames - a->rd; if (n > e) n = e; memcpy(d + k * a->al, a->ring + a->rd * a->al, n * a->al); a->rd = (a->rd + n) % a->frames; k += n; }
    memset(d + got * a->al, a->bits == 8 ? 0x80 : 0, (want - got) * a->al); a->fill -= got; a->played += got; pthread_mutex_unlock(&a->m); b->mAudioDataByteSize = want * a->al; AudioQueueEnqueueBuffer(q, b, 0, NULL); if (a->run) sig(a->ev); }
/* a filled capture buffer: its frames are appended to the ring; when the program has not read for a while the oldest
   frames give way (Windows marks that as a glitch, AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY, on the next packet) */
static void icb(void *u, AudioQueueRef q, AudioQueueBufferRef b, const AudioTimeStamp *t, UInt32 np, const AudioStreamPacketDescription *pd) {
    acl *a = u; w64_thread_attach(); uint32_t n = b->mAudioDataByteSize / a->al; const uint8_t *src = b->mAudioData;
    pthread_mutex_lock(&a->m);
    if (a->run && n) {
        if (n > a->frames) { src += (n - a->frames) * a->al; n = a->frames; }
        /* a packet the program holds (GetBuffer, no ReleaseBuffer yet) keeps its frames: ReleaseBuffer moves past them
           by count, so the newest frames give way instead, or it would skip frames it never saw */
        if (a->fill + n > a->frames && a->held) { n = a->frames - a->fill; a->silence = 1; }
        else if (a->fill + n > a->frames) { uint32_t drop = a->fill + n - a->frames; a->rd = (a->rd + drop) % a->frames; a->fill -= drop; a->played += drop; a->silence = 1; }
        uint32_t wr = (a->rd + a->fill) % a->frames;
        for (uint32_t k = 0; k < n;) { uint32_t m = n - k, e = a->frames - wr; if (m > e) m = e; memcpy(a->ring + wr * a->al, src + k * a->al, m * a->al); wr = (wr + m) % a->frames; k += m; }
        a->fill += n; }
    pthread_mutex_unlock(&a->m); AudioQueueEnqueueBuffer(q, b, 0, NULL); if (a->run) sig(a->ev); }
static H uint32_t ac_init(acl *a, uint32_t mode, uint32_t fl, int64_t dur, int64_t per, const uint8_t *w, void *g) { SND("ac_init");
    if (a->q) return 0x88890002u; uint16_t f[9] = {0}; memcpy(f, w, 16); uint32_t tag = f[0], rate; memcpy(&rate, w + 4, 4); if (tag == 0xfffe) tag = *(uint16_t *)(w + 24); if (tag != 1 && tag != 3) return 0x88890008u;
    a->ch = f[1]; a->rate = rate; a->al = f[6]; a->bits = f[7]; a->per = rate / 100; uint32_t n = (uint32_t)(dur * rate / 10000000); if (n < a->per * 3) n = a->per * 3; a->frames = n; a->ring = calloc(n, a->al); a->tmp = calloc(n, a->al);
    AudioStreamBasicDescription d = {rate, kAudioFormatLinearPCM, (tag == 3 ? kAudioFormatFlagIsFloat : a->bits > 8 ? kAudioFormatFlagIsSignedInteger : 0) | kAudioFormatFlagIsPacked, a->al, 1, a->al, a->ch, (uint32_t)a->bits, 0};
    if (a->cap) {   /* capture: Core Audio fills queue buffers of one period; each lands in the ring the program reads */
        if (AudioQueueNewInput(&d, icb, a, NULL, NULL, 0, &a->q)) return 0x88890008u; fprintf(stderr, "wasapi: sound in %u Hz, %u channels, %d bits\n", rate, a->ch, a->bits);
        for (int i = 0; i < 3; i++) { AudioQueueBufferRef b; AudioQueueAllocateBuffer(a->q, a->per * a->al, &b); AudioQueueEnqueueBuffer(a->q, b, 0, NULL); } return 0; }
    if (AudioQueueNewOutput(&d, wcb, a, NULL, NULL, 0, &a->q)) return 0x88890008u; fprintf(stderr, "wasapi: sound out %u Hz, %u channels, %d bits\n", rate, a->ch, a->bits);
    for (int i = 0; i < 3; i++) { AudioQueueBufferRef b; AudioQueueAllocateBuffer(a->q, a->per * a->al, &b); memset(b->mAudioData, a->bits == 8 ? 0x80 : 0, b->mAudioDataByteSize = a->per * a->al); AudioQueueEnqueueBuffer(a->q, b, 0, NULL); } return 0; }
static H uint32_t ac_size(acl *a, uint32_t *n) { SND("ac_size"); *n = a->frames; return a->q ? 0 : 0x88890001u; }
static H uint32_t ac_lat(acl *a, int64_t *n) { SND("ac_lat"); *n = 300000; return 0; }
static H uint32_t ac_pad(acl *a, uint32_t *n) { SND("ac_pad"); pthread_mutex_lock(&a->m); *n = a->fill; pthread_mutex_unlock(&a->m); return 0; }
static uint8_t *mixfmt(void) { uint8_t *w = cotask(40); memset(w, 0, 40); uint16_t h[8] = {0xfffe, 2, 48000, 0, 0, 0, 8, 32}; memcpy(w, h, 4); uint32_t r = 48000, bs = 384000; memcpy(w + 4, &r, 4); memcpy(w + 8, &bs, 4); uint16_t t[4] = {8, 32, 22, 32}; memcpy(w + 12, t, 8); uint32_t m = 3; memcpy(w + 20, &m, 4); static const uint8_t g[16] = {3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}; memcpy(w + 24, g, 16); return w; }
static H uint32_t ac_supp(acl *a, uint32_t m, const uint8_t *w, void **o) { SND("ac_supp"); if (o) *o = 0; uint16_t tag; memcpy(&tag, w, 2); if (tag == 0xfffe) memcpy(&tag, w + 24, 2); return tag == 1 || tag == 3 ? 0 : 0x88890008u; }
static H uint32_t ac_mix(acl *a, void **o) { SND("ac_mix"); *o = mixfmt(); return 0; }
static H uint32_t ac_per(acl *a, int64_t *d, int64_t *m) { SND("ac_per"); if (d) *d = 100000; if (m) *m = 100000; return 0; }
static H uint32_t ac_start(acl *a) { SND("ac_start"); if (!a->q) return 0x88890001u; if (a->run) return 0x88890005u; a->run = 1; AudioQueueStart(a->q, NULL); sig(a->ev); return 0; }
static H uint32_t ac_stop(acl *a) { SND("ac_stop"); if (a->q && a->run) AudioQueuePause(a->q); a->run = 0; return 0; }
static H uint32_t ac_reset(acl *a) { SND("ac_reset"); pthread_mutex_lock(&a->m); a->fill = a->rd = 0; a->played = 0; pthread_mutex_unlock(&a->m); return 0; }
static H uint32_t ac_ev(acl *a, void *e) { SND("ac_ev"); a->ev = e; return 0; }
static H uint32_t ac_svc(acl *a, const uint32_t *i, void **o) { SND("ac_svc"); switch (i[0]) { case 0xf294acfc: if (a->cap) break; *o = &a->ren; return 0; case 0xc8adbd64: if (!a->cap) break; *o = &a->capc; return 0; case 0xcd63314f: *o = &a->clk; return 0; case 0x87ce5498: *o = &a->svol; return 0; case 0x93014887: *o = &a->vol; return 0; } *o = 0; return 0x80004002u; }
static H uint32_t ac_offl(acl *a, uint32_t c, int *o) { SND("ac_offl"); *o = 0; return 0; }
static H uint32_t ac_lim(acl *a, void *f, int e, int64_t *mn, int64_t *mx) { SND("ac_lim"); *mn = 100000; *mx = 20000000; return 0; }
static H uint32_t ac_eng(acl *a, void *f, uint32_t *d, uint32_t *fu, uint32_t *mn, uint32_t *mx) { SND("ac_eng"); *d = *mn = *mx = 480; *fu = 1; return 0; }
static H uint32_t ac_cur(acl *a, void **f, uint32_t *p) { SND("ac_cur"); *f = mixfmt(); *p = 480; return 0; }
static H uint32_t ac_ishared(acl *a, uint32_t fl, uint32_t p, const uint8_t *w, void *g) { SND("ac_ishared"); uint32_t r; memcpy(&r, w + 4, 4); return ac_init(a, 0, fl, (int64_t)p * 3 * 10000000 / r, 0, w, g); }
static H uint32_t ar_get(com *c, uint32_t n, void **o) { SND("ar_get"); acl *a = OF(c, ren); pthread_mutex_lock(&a->m); int bad = n > a->frames - a->fill; pthread_mutex_unlock(&a->m); if (bad) { *o = 0; return 0x88890006u; } *o = a->tmp; a->held = n; return 0; }
static H uint32_t ar_rel(com *c, uint32_t n, uint32_t fl) { SND("ar_rel"); acl *a = OF(c, ren); if (fl & 2) memset(a->tmp, a->bits == 8 ? 0x80 : 0, n * a->al); if (a->mute || a->v < .999f) { uint32_t k = n * a->ch; float v = a->mute ? 0 : a->v; if (a->bits == 32) for (uint32_t i = 0; i < k; i++) ((float *)a->tmp)[i] *= v; else if (a->bits == 16) for (uint32_t i = 0; i < k; i++) ((int16_t *)a->tmp)[i] *= v; }
    pthread_mutex_lock(&a->m); uint32_t wr = (a->rd + a->fill) % a->frames; for (uint32_t k = 0; k < n;) { uint32_t m = n - k, e = a->frames - wr; if (m > e) m = e; memcpy(a->ring + wr * a->al, a->tmp + k * a->al, m * a->al); wr = (wr + m) % a->frames; k += m; } a->fill += n; pthread_mutex_unlock(&a->m); return 0; }
static H uint32_t ck_freq(com *c, uint64_t *f) { SND("ck_freq"); *f = OF(c, clk)->rate; return 0; }
static H uint32_t ck_pos(com *c, uint64_t *p, uint64_t *q) { SND("ck_pos"); *p = OF(c, clk)->played; if (q) *q = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 100; return 0; }
static H uint32_t ck_ch(com *c, uint32_t *o) { SND("ck_ch"); *o = 0; return 0; }
static H uint32_t sv_set(com *c, float v, void *g) { SND("sv_set"); OF(c, svol)->v = v; return 0; }
static H uint32_t sv_get(com *c, float *v) { SND("sv_get"); *v = OF(c, svol)->v; return 0; }
static H uint32_t sv_mute(com *c, int v, void *g) { SND("sv_mute"); OF(c, svol)->mute = v; return 0; }
static H uint32_t sv_gmute(com *c, int *v) { SND("sv_gmute"); *v = OF(c, svol)->mute; return 0; }
static H uint32_t vs_n(com *c, uint32_t *n) { SND("vs_n"); *n = OF(c, vol)->ch; return 0; }
static H uint32_t vs_set(com *c, uint32_t i, float v) { SND("vs_set"); OF(c, vol)->v = v; return 0; }
static H uint32_t vs_get(com *c, uint32_t i, float *v) { SND("vs_get"); *v = OF(c, vol)->v; return 0; }
static H uint32_t vs_all(com *c, uint32_t n, const float *v) { SND("vs_all"); if (n) OF(c, vol)->v = v[0]; return 0; }
static H uint32_t vs_gall(com *c, uint32_t n, float *v) { SND("vs_gall"); while (n--) v[n] = OF(c, vol)->v; return 0; }
/* IAudioCaptureClient: one packet (up to one period) at a time, as Windows hands them out */
static H uint32_t cc_get(com *c, uint8_t **d, uint32_t *n, uint32_t *fl, uint64_t *pos, uint64_t *qpc) { SND("cc_get"); acl *a = OF(c, capc);
    pthread_mutex_lock(&a->m); uint32_t k = a->fill < a->per ? a->fill : a->per;
    if (!k) { pthread_mutex_unlock(&a->m); *d = 0; *n = 0; if (fl) *fl = 0; return 0x08890001u; }   /* AUDCLNT_S_BUFFER_EMPTY */
    for (uint32_t j = 0, r = a->rd; j < k;) { uint32_t m = k - j, e = a->frames - r; if (m > e) m = e; memcpy(a->tmp + j * a->al, a->ring + r * a->al, m * a->al); r = (r + m) % a->frames; j += m; }
    if (fl) *fl = a->silence ? 1 : 0; a->silence = 0; if (pos) *pos = a->played; if (qpc) *qpc = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 100;
    a->held = k; pthread_mutex_unlock(&a->m); *d = a->tmp; *n = k; return 0; }
static H uint32_t cc_rel(com *c, uint32_t n) { SND("cc_rel"); acl *a = OF(c, capc); pthread_mutex_lock(&a->m); if (n > a->fill) n = a->fill; a->rd = (a->rd + n) % a->frames; a->fill -= n; a->played += n; a->held = 0; pthread_mutex_unlock(&a->m); return 0; }
static H uint32_t cc_next(com *c, uint32_t *n) { SND("cc_next"); acl *a = OF(c, capc); pthread_mutex_lock(&a->m); *n = a->fill < a->per ? a->fill : a->per; pthread_mutex_unlock(&a->m); return 0; }
static void *cc_vt[] = {UNK, F(cc_get), F(cc_rel), F(cc_next)};
static H uint32_t ac_rel(acl *a) { SND("ac_rel"); int r = __sync_sub_and_fetch(&a->c.ref, 1); if (!r) { a->run = 0; a->ev = 0; if (a->q) AudioQueueDispose(a->q, true); } return r; }
static H uint32_t ac_qi(acl *a, const uint32_t *i, void **o) { SND("ac_qi"); if (i[0] != 0 && i[0] != 0x1cb9ad4c && i[0] != 0x726778cd && i[0] != 0x7ed4ee07) { *o = 0; return 0x80004002u; } *o = a; a->c.ref++; return 0; }
static void *ac_vt[] = {F(ac_qi), F(c_add), F(ac_rel), F(ac_init), F(ac_size), F(ac_lat), F(ac_pad), F(ac_supp), F(ac_mix), F(ac_per), F(ac_start), F(ac_stop), F(ac_reset), F(ac_ev), F(ac_svc), F(ac_offl), F(s_ok), F(ac_lim), F(ac_eng), F(ac_cur), F(ac_ishared)},
    *ar_vt[] = {UNK, F(ar_get), F(ar_rel)}, *ck_vt[] = {UNK, F(ck_freq), F(ck_pos), F(ck_ch)}, *sv_vt[] = {UNK, F(sv_set), F(sv_get), F(sv_mute), F(sv_gmute)}, *vs_vt[] = {UNK, F(vs_n), F(vs_set), F(vs_get), F(vs_all), F(vs_gall)};
static H uint32_t ps_n(com *c, uint32_t *n) { SND("ps_n"); *n = 1; return 0; }
static H uint32_t ps_val(com *c, const uint32_t *k, uint8_t *v) { SND("ps_val"); if (getenv("W64_SND")) fprintf(stderr, "snd key %08x %u\n", k[0], k[4]); memset(v, 0, 24); if (k[0] == 0xa45c254e || k[0] == 0x026e516e) {   /* device names, incl. PKEY_DeviceInterface_FriendlyName (FFXIV reads it) */ const char *s = c->a ? "Mac microphone" : "Mac speakers"; uint16_t *t = cotask(64); int i = 0; do t[i] = s[i]; while (s[i++]); *(uint16_t *)v = 31; memcpy(v + 8, &t, 8); } else if (k[0] == 0x1da5d803) { static const char s[] = "{6d616373-706b-7200-8000-00aa00389b71}"; uint16_t *t = cotask(96); int i = 0; do t[i] = s[i]; while (s[i++]); *(uint16_t *)v = 31; memcpy(v + 8, &t, 8); } else if (k[0] == 0xf19f064d) { *(uint16_t *)v = 65; uint32_t n = 40; memcpy(v + 8, &n, 4); void *m = mixfmt(); memcpy(v + 16, &m, 8); } return 0; }
static void *ps_vt[] = {UNK, F(ps_n), F(s_notimpl), F(ps_val), F(s_ok), F(s_ok)};
static H uint32_t dv_act(com *c, const uint32_t *i, uint32_t x, void *p, void **o) { SND("dv_act"); if (i[0] != 0x1cb9ad4c && i[0] != 0x726778cd && i[0] != 0x7ed4ee07) { *o = 0; return 0x80004002u; } acl *a = (acl *)mk(ac_vt, sizeof *a); a->v = 1; pthread_mutex_init(&a->m, 0); a->ren = (com){ar_vt, 1}; a->clk = (com){ck_vt, 1}; a->svol = (com){sv_vt, 1}; a->vol = (com){vs_vt, 1}; a->capc = (com){cc_vt, 1}; a->cap = c->a != 0; *o = a; return 0; }
static H uint32_t dv_props(com *c, uint32_t m, void **o) { SND("dv_props"); com *p = mk(ps_vt, sizeof(com)); p->a = c->a; *o = p; return 0; }
static H uint32_t dv_id(com *c, void **o) { SND("dv_id"); const char *s = c->a ? "{0.0.1.00000000}.{mac-in}" : "{0.0.0.00000000}.{mac}"; uint16_t *t = cotask(64); int i = 0; do t[i] = s[i]; while (s[i++]); *o = t; return 0; }
static H uint32_t dv_state(com *c, uint32_t *s) { SND("dv_state"); *s = 1; return 0; }
static H uint32_t dv_flow(com *c, uint32_t *s) { SND("dv_flow"); *s = 0; return 0; }
/* a device also answers as IMMEndpoint, whose only method sits where Activate is */
static H uint32_t dv_flowc(com *c, uint32_t *s) { SND("dv_flowc"); *s = 1; return 0; }
static void *ep_vt[] = {UNK, F(dv_flow)}, *epc_vt[] = {UNK, F(dv_flowc)}; static com g_ep = {ep_vt, 1}, g_epc = {epc_vt, 1};
static H uint32_t dv_qi(com *c, const uint32_t *i, void **o) { SND("dv_qi"); if (i[0] == 0x1be09788) { *o = c->a ? &g_epc : &g_ep; return 0; } *o = c; return 0; }
/* the capture device: the same object kinds, marked by its a field (pointing at itself) */
static void *dv_vt[] = {F(dv_qi), F(c_add), F(c_rel), F(dv_act), F(dv_props), F(dv_id), F(dv_state)}; static com g_dv = {dv_vt, 1}, g_dvc = {dv_vt, 1, &g_dvc};
#if TARGET_OS_IOS
static int g_hasin(void) { return 0; }   /* no capture device is offered on iOS/iPadOS (it would need the microphone permission) */
#else
static int g_hasin(void) {   /* the Mac has an input device (a microphone, a line in, an interface) */
    AudioObjectPropertyAddress pa = { kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioDeviceID d = 0; UInt32 n = sizeof d; return !AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, NULL, &n, &d) && d != 0; }
#endif
/* a device collection: eRender (0) the speakers, eCapture (1) the input when there is one, eAll (2) both */
typedef struct { com c; int n; com *d[2]; } dcl;
static H uint32_t dc_n(com *c, uint32_t *n) { SND("dc_n"); *n = ((dcl *)c)->n; return 0; }
static H uint32_t dc_it(com *c, uint32_t i, void **o) { SND("dc_it"); dcl *l = (dcl *)c; if (i >= (uint32_t)l->n) return 0x80070057u; *o = l->d[i]; return 0; }
static void *dc_vt[] = {UNK, F(dc_n), F(dc_it)};
static H uint32_t de_enum(com *c, uint32_t flow, uint32_t st, void **o) { SND("de_enum"); dcl *d = (dcl *)mk(dc_vt, sizeof *d);
    if (flow != 1) d->d[d->n++] = &g_dv; if (flow != 0 && g_hasin()) d->d[d->n++] = &g_dvc; *o = d; return 0; }
static H uint32_t de_def(com *c, uint32_t flow, uint32_t role, void **o) { SND("de_def"); if (flow == 1) { if (!g_hasin()) { *o = 0; return 0x80070490u; } *o = &g_dvc; return 0; } *o = &g_dv; return 0; }
static H uint32_t de_get(com *c, const uint16_t *id, void **o) { SND("de_get"); int in = 0; for (int k = 0; id && id[k] && k < 64; k++) if (id[k] == '-' && id[k + 1] == 'i' && id[k + 2] == 'n') in = 1; *o = in ? &g_dvc : &g_dv; return 0; }
static void *de_vt[] = {UNK, F(de_enum), F(de_def), F(de_get), F(s_ok), F(s_ok)};
/* ---------------------------------------------------------------- XAudio2 */
#define MAXV 1024
#define QN 480
typedef struct voice voice;
typedef struct { uint32_t fl, len; const uint8_t *d; uint32_t pb, pl, lb, ll, lc; uint64_t ctx; int started; int16_t *dec; } xbuf;
struct voice { void **vt; int kind, dead; struct xa *x; uint32_t ch, rate, stage, flags; int nd; voice *dst[8]; float *mat[8]; float vol, chv[16]; uint32_t ftype; float ff, fq, fl[16], fb[16];
    uint32_t tag, bits, al, spb; void **cb; float ratio; int play, tails; xbuf q[68]; int qn; double pos; uint64_t played; float mix[QN * 8]; uint64_t died; float last[8]; };
typedef struct xa { void **vt; int ref, v27; pthread_mutex_t m; voice *v[MAXV]; int nv; voice *master; AudioQueueRef q; pthread_t th; int run; uint64_t pass; void **ecb[4]; } xa;
static voice *g_dead[MAXV]; static int g_ndead;
/* the engine lock is never held while the game's own callbacks run */
static void vcb(xa *x, voice *v, int slot, uint64_t a) { if (!v->cb) return; void **vt = *(void ***)v->cb; pthread_mutex_unlock(&x->m); ((H void (*)(void *, uint64_t))A64_FN(vt[slot]))(v->cb, a); pthread_mutex_lock(&x->m); }
static const int ad1[7] = {256, 512, 0, 192, 240, 460, 392}, ad2[7] = {0, -256, 0, 64, 0, -208, -232}, adt[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};
static int16_t *adpcm(const uint8_t *s, uint32_t len, uint32_t ch, uint32_t al, uint32_t *frames) {
    uint32_t spb = (al - 7 * ch) * 2 / ch + 2, nb = len / al; int16_t *o = malloc((size_t)(nb ? nb : 1) * spb * ch * 2), *w = o;
    for (uint32_t b = 0; b < nb; b++, s += al) { int p[2], d[2], s1[2], s2[2]; const uint8_t *q = s; for (uint32_t c = 0; c < ch; c++) p[c] = *q++ % 7; for (uint32_t c = 0; c < ch; c++, q += 2) d[c] = (int16_t)(q[0] | q[1] << 8); for (uint32_t c = 0; c < ch; c++, q += 2) s1[c] = (int16_t)(q[0] | q[1] << 8); for (uint32_t c = 0; c < ch; c++, q += 2) s2[c] = (int16_t)(q[0] | q[1] << 8);
        for (uint32_t c = 0; c < ch; c++) *w++ = s2[c]; for (uint32_t c = 0; c < ch; c++) *w++ = s1[c]; uint32_t n = (spb - 2) * ch; for (uint32_t i = 0; i < n; i++) { uint32_t c = i % ch; int nb4 = i & 1 ? q[i / 2] & 15 : q[i / 2] >> 4, sn = nb4 > 7 ? nb4 - 16 : nb4; int v = ((s1[c] * ad1[p[c]] + s2[c] * ad2[p[c]]) >> 8) + sn * d[c]; v = v > 32767 ? 32767 : v < -32768 ? -32768 : v; s2[c] = s1[c]; s1[c] = v; *w++ = v; d[c] = adt[nb4] * d[c] >> 8; if (d[c] < 16) d[c] = 16; } }
    *frames = nb * spb; return o; }
static uint32_t bframes(voice *v, xbuf *b) { if (v->tag == 2) return b->len; return b->len / v->al; }
static void fetch(voice *v, xbuf *b, uint32_t i, float *o) { uint32_t ch = v->ch; if (b->dec) { for (uint32_t c = 0; c < ch; c++) o[c] = b->dec[i * ch + c] / 32768.f; return; } const uint8_t *p = b->d + (size_t)i * v->al;
    for (uint32_t c = 0; c < ch; c++) switch (v->tag == 3 ? 33 : v->bits) { case 33: memcpy(&o[c], p + 4 * c, 4); break; case 16: o[c] = ((const int16_t *)p)[c] / 32768.f; break; case 8: o[c] = (p[c] - 128) / 128.f; break; case 24: o[c] = (int32_t)((uint32_t)p[3 * c] << 8 | p[3 * c + 1] << 16 | (uint32_t)p[3 * c + 2] << 24) / 2147483648.f; break; default: o[c] = ((const int32_t *)p)[c] / 2147483648.f; } }
static void popbuf(voice *v) { free(v->q[0].dec); memmove(v->q, v->q + 1, sizeof(xbuf) * --v->qn); v->pos = -1; }
static void vsend(voice *v, float *in, uint32_t n) { uint32_t ch = v->ch; for (uint32_t c = 0; c < ch && c < 16; c++) { float g = v->vol * v->chv[c]; if (g != 1) for (uint32_t i = 0; i < n; i++) in[i * ch + c] *= g; }
    if (v->flags & 8) for (uint32_t c = 0; c < ch; c++) if (!(v->ftype == 0 && v->ff >= 1)) for (uint32_t i = 0; i < n; i++) { float *s = &in[i * ch + c]; float lo = v->fl[c] + v->ff * v->fb[c], hi = *s - lo - v->fq * v->fb[c], ba = v->fb[c] + v->ff * hi; v->fl[c] = lo; v->fb[c] = ba; *s = v->ftype == 0 ? lo : v->ftype == 1 ? ba : v->ftype == 2 ? hi : lo + hi; }
    for (int d = 0; d < v->nd; d++) { voice *t = v->dst[d]; if (!t || t->dead) continue; float *m = v->mat[d]; uint32_t tc = t->ch; for (uint32_t o = 0; o < tc; o++) for (uint32_t c = 0; c < ch; c++) { float g = m[o * ch + c]; if (g != 0) for (uint32_t i = 0; i < n; i++) t->mix[i * tc + o] += in[i * ch + c] * g; } } }
static void defmat(voice *v, int d) { voice *t = v->dst[d]; free(v->mat[d]); uint32_t s = v->ch, o = t->ch; float *m = v->mat[d] = calloc(s * o, 4); if (s == 1) { for (uint32_t i = 0; i < o && i < 2; i++) m[i] = 1; } else if (o == 1) for (uint32_t i = 0; i < s; i++) m[i] = 1.f / s; else { for (uint32_t i = 0; i < s && i < o; i++) m[i * s + i] = 1; if (o == 2 && s >= 6) { m[2] = m[s + 2] = .7f; m[4] = .7f; m[s + 5] = .7f; } } }
static void srcmix(xa *x, voice *v) {
    float out[QN * 8]; memset(out, 0, sizeof out); uint32_t ch = v->ch; uint32_t i = 0; double step = (double)v->rate * v->ratio / x->master->rate; if (!v->play) return; vcb(x, v, 0, 0); int any = 0;
    while (i < QN && !v->dead && v->play) { if (!v->qn) break; xbuf *b = &v->q[0]; if (!b->started) { b->started = 1; double carry = v->pos > 0 && v->pos < 1 ? v->pos : 0; v->pos = b->pb + carry; uint64_t c = b->ctx; vcb(x, v, 3, c); continue; }
        uint32_t tot = bframes(v, b), end = b->pl ? b->pb + b->pl : tot; if (end > tot) end = tot; int loop = b->lc > 0; uint32_t le = b->ll ? b->lb + b->ll : end; if (le > tot) le = tot; uint32_t lim = loop ? le : end; if (v->pos < 0) v->pos = b->pb;
        while (i < QN && v->pos < lim) { uint32_t k = (uint32_t)v->pos; float f = v->pos - k, a[8], z[8]; fetch(v, b, k, a); if (f > 0) { if (k + 1 < lim) fetch(v, b, k + 1, z); else if (loop) fetch(v, b, b->lb < tot ? b->lb : 0, z); else if (v->qn > 1 && v->q[1].pb < bframes(v, &v->q[1])) fetch(v, &v->q[1], v->q[1].pb, z); else memcpy(z, a, sizeof z); for (uint32_t c = 0; c < ch; c++) a[c] += (z[c] - a[c]) * f; } memcpy(out + i * ch, a, ch * 4); i++; v->pos += step; any = 1; v->played += step >= 1 ? (uint64_t)step : (uint32_t)v->pos != k; }
        if (v->pos >= lim) { double over = v->pos - lim; if (loop && le > b->lb) { if (b->lc != 255) b->lc--; v->pos = b->lb + fmod(over, le - b->lb); uint64_t c = b->ctx; vcb(x, v, 5, c); } else { uint64_t c = b->ctx; int eos = b->fl & 0x40; popbuf(v); v->pos = over < 1 ? over : 0; if (eos) { v->pos = 0; v->played = 0; } vcb(x, v, 4, c); if (eos) vcb(x, v, 2, 0); } } }
    if (any && !v->dead) vsend(v, out, QN); if (!v->dead) vcb(x, v, 1, 0); }
static int bystage(const void *a, const void *b) { return (int)(*(voice **)a)->stage - (int)(*(voice **)b)->stage; }
static void ecb(xa *x, int s) { for (int i = 0; i < 4; i++) if (x->ecb[i]) { void **vt = *(void ***)x->ecb[i]; void *o = x->ecb[i]; pthread_mutex_unlock(&x->m); ((H void (*)(void *))A64_FN(vt[s]))(o); pthread_mutex_lock(&x->m); } }
static void xcb(void *u, AudioQueueRef q, AudioQueueBufferRef b) { xa *x = u; w64_thread_attach(); pthread_mutex_lock(&x->m); x->th = pthread_self(); x->pass++; float *d = b->mAudioData; memset(d, 0, b->mAudioDataByteSize = QN * 8);
    if (x->run && x->master) { ecb(x, 0); voice *l[MAXV], *sm[64]; int n = 0, ns = 0; for (int i = 0; i < x->nv; i++) { voice *v = x->v[i]; if (v->kind == 0) l[n++] = v; else { memset(v->mix, 0, sizeof v->mix); if (v->kind == 1 && ns < 64) sm[ns++] = v; } }
        for (int i = 0; i < n; i++) if (!l[i]->dead) srcmix(x, l[i]); qsort(sm, ns, sizeof *sm, bystage); for (int i = 0; i < ns; i++) if (!sm[i]->dead) vsend(sm[i], sm[i]->mix, QN);
        voice *m = x->master; if (m) { uint32_t c = m->ch; float g = m->vol; for (int i = 0; i < QN; i++) { float *s = m->mix + i * c, L = s[0], R = c > 1 ? s[1] : s[0]; if (c >= 6) { L += .7f * (s[2] + s[4]); R += .7f * (s[2] + s[5]); if (c >= 8) { L += .7f * s[6]; R += .7f * s[7]; } } else if (c == 4) { L += .7f * s[2]; R += .7f * s[3]; } L *= g; R *= g; d[2 * i] = L > 1 ? 1 : L < -1 ? -1 : L; d[2 * i + 1] = R > 1 ? 1 : R < -1 ? -1 : R; } } ecb(x, 1); }
    x->th = 0; pthread_mutex_unlock(&x->m); AudioQueueEnqueueBuffer(q, b, 0, NULL); }
#define LK(x) pthread_mutex_lock(&(x)->m)
#define UL(x) pthread_mutex_unlock(&(x)->m)
static voice *newv(xa *x, int kind, uint32_t ch, uint32_t rate) { voice *v = 0; for (int i = 0; i < g_ndead; i++) if (g_dead[i]->x == x && x->pass - g_dead[i]->died > 200) { v = g_dead[i]; g_dead[i] = g_dead[--g_ndead]; break; } if (!v) v = malloc(sizeof *v); memset(v, 0, sizeof *v); v->x = x; v->kind = kind; v->ch = ch < 1 ? 1 : ch > 8 ? 8 : ch; v->rate = rate; v->vol = v->ratio = v->ff = v->fq = 1; for (int i = 0; i < 16; i++) v->chv[i] = 1; v->pos = -1; if (x->nv < MAXV) x->v[x->nv++] = v; return v; }
static void setdst(voice *v, const uint8_t *s) { for (int i = 0; i < v->nd; i++) { free(v->mat[i]); v->mat[i] = 0; } v->nd = 0; if (!s) { if (v->x->master && v->kind < 2) { v->dst[0] = v->x->master; v->nd = 1; defmat(v, 0); } return; } uint32_t n; uint8_t *p; memcpy(&n, s, 4); memcpy(&p, s + 4, 8); for (uint32_t i = 0; i < n && i < 8; i++) { memcpy(&v->dst[i], p + 12 * i + 4, 8); v->nd++; defmat(v, i); } }
static H void v_det(voice *v, uint32_t *o) { if (v->x->v27) { o[0] = v->flags; o[1] = v->ch; o[2] = v->rate; } else { o[0] = v->flags; o[1] = v->flags; o[2] = v->ch; o[3] = v->rate; } }
static H uint32_t v_out(voice *v, const uint8_t *s) { LK(v->x); setdst(v, s); UL(v->x); return 0; }
static H uint32_t v_geff(voice *v, uint32_t i, int *o) { *o = 0; return 0; }
static H uint32_t v_gefp(voice *v, uint32_t i, void *o, uint32_t n) { memset(o, 0, n); return 0; }
static H uint32_t v_sfil(voice *v, const uint32_t *p, uint32_t op) { LK(v->x); v->ftype = p[0]; memcpy(&v->ff, p + 1, 4); memcpy(&v->fq, p + 2, 4); UL(v->x); return 0; }
static H void v_gfil(voice *v, uint32_t *p) { p[0] = v->ftype; memcpy(p + 1, &v->ff, 4); memcpy(p + 2, &v->fq, 4); }
static H void v_gofil(voice *v, void *d, uint32_t *p) { p[0] = 0; float one[2] = {1, 1}; memcpy(p + 1, one, 8); }
static H uint32_t v_svol(voice *v, float f, uint32_t op) { v->vol = f; return 0; }
static H void v_gvol(voice *v, float *f) { *f = v->vol; }
static H uint32_t v_scv(voice *v, uint32_t n, const float *f, uint32_t op) { for (uint32_t i = 0; i < n && i < 16; i++) v->chv[i] = f[i]; return 0; }
static H void v_gcv(voice *v, uint32_t n, float *f) { for (uint32_t i = 0; i < n && i < 16; i++) f[i] = v->chv[i]; }
static H uint32_t v_smat(voice *v, voice *d, uint32_t s, uint32_t o, const float *m, uint32_t op) { uint32_t r = 0x88960001u; LK(v->x); for (int i = 0; i < v->nd; i++) if (!d || v->dst[i] == d) { if (s == v->ch && o == v->dst[i]->ch) { memcpy(v->mat[i], m, s * o * 4); r = 0; } break; } UL(v->x); return r; }
static H void v_gmat(voice *v, voice *d, uint32_t s, uint32_t o, float *m) { LK(v->x); for (int i = 0; i < v->nd; i++) if (!d || v->dst[i] == d) { if (s == v->ch && o == v->dst[i]->ch) memcpy(m, v->mat[i], s * o * 4); break; } UL(v->x); }
static H void v_destroy(voice *v) { xa *x = v->x; LK(x); v->dead = 1; for (int i = 0; i < x->nv; i++) if (x->v[i] == v) { x->v[i] = x->v[--x->nv]; break; } if (x->master == v) x->master = 0; uint64_t p = x->pass; int in = x->th && !pthread_equal(x->th, pthread_self()); UL(x);
    for (int i = 0; in && i < 200; i++) { usleep(500); LK(x); in = x->th && x->pass == p; UL(x); }   /* a callback already running must finish first */
    LK(x); for (int i = 0; i < v->qn; i++) free(v->q[i].dec); v->qn = 0; for (int i = 0; i < x->nv; i++) for (int k = 0; k < x->v[i]->nd; k++) if (x->v[i]->dst[k] == v) { voice *w = x->v[i]; free(w->mat[k]); w->nd--; w->dst[k] = w->dst[w->nd]; w->mat[k] = w->mat[w->nd]; w->mat[w->nd] = 0; k--; } for (int i = 0; i < v->nd; i++) { free(v->mat[i]); v->mat[i] = 0; } v->nd = 0; v->died = x->pass; if (g_ndead < MAXV) g_dead[g_ndead++] = v; UL(x); }
static H uint32_t s_start(voice *v, uint32_t f, uint32_t op) { v->play = 1; return 0; }
static H uint32_t s_stop(voice *v, uint32_t f, uint32_t op) { v->play = 0; return 0; }
static H uint32_t s_submit(voice *v, const uint8_t *p, const void *wma) { xbuf b; memset(&b, 0, sizeof b); memcpy(&b.fl, p, 8); memcpy(&b.d, p + 8, 8); memcpy(&b.pb, p + 16, 20); memcpy(&b.ctx, p + 36, 8); if (!b.d || !b.len) return 0x88960001u; if (v->tag == 2) { uint32_t n; b.dec = adpcm(b.d, b.len, v->ch, v->al, &n); b.len = n; } LK(v->x); uint32_t r = 0; if (v->qn >= 64) { free(b.dec); r = 0x88960001u; } else v->q[v->qn++] = b; UL(v->x); return r; }
static H uint32_t s_flush(voice *v) { xa *x = v->x; LK(x); int keep = v->play && v->qn && v->q[0].started; uint64_t c[68]; int n = 0; for (int i = keep; i < v->qn; i++) { c[n++] = v->q[i].ctx; free(v->q[i].dec); } v->qn = keep; if (!keep) v->pos = -1; UL(x); if (v->cb) for (int i = 0; i < n; i++) { void **vt = *(void ***)v->cb; ((H void (*)(void *, uint64_t))vt[4])(v->cb, c[i]); } return 0; }
static H uint32_t s_disc(voice *v) { LK(v->x); if (v->qn) v->q[v->qn - 1].fl |= 0x40; UL(v->x); return 0; }
static H uint32_t s_exit(voice *v, uint32_t op) { LK(v->x); if (v->qn) v->q[0].lc = 0; UL(v->x); return 0; }
static H void s_state(voice *v, uint8_t *o, uint32_t fl) { LK(v->x); uint64_t c = v->qn ? v->q[0].ctx : 0; uint32_t n = v->qn; memcpy(o, &c, 8); memcpy(o + 8, &n, 4); memcpy(o + 12, &v->played, 8); UL(v->x); }
static H uint32_t s_sfr(voice *v, float r, uint32_t op) { v->ratio = r < .0009765625f ? .0009765625f : r; return 0; }
static H void s_gfr(voice *v, float *r) { *r = v->ratio; }
static H uint32_t s_ssr(voice *v, uint32_t r) { v->rate = r; return 0; }
static H uint32_t m_mask(voice *v, uint32_t *m) { *m = v->ch == 8 ? 0x63f : v->ch == 6 ? 0x3f : v->ch == 1 ? 4 : 3; return 0; }
#define VB F(v_det), F(v_out), F(s_ok), F(s_ok), F(s_ok), F(v_geff), F(s_ok), F(v_gefp), F(v_sfil), F(v_gfil), F(s_ok), F(v_gofil), F(v_svol), F(v_gvol), F(v_scv), F(v_gcv), F(v_smat), F(v_gmat), F(v_destroy)
static void *sub_vt[] = {VB}, *mst_vt[] = {VB, F(m_mask)}, *src_vt[] = {VB, F(s_start), F(s_stop), F(s_submit), F(s_flush), F(s_disc), F(s_exit), F(s_state), F(s_sfr), F(s_gfr), F(s_ssr)};
static H uint32_t x_rel(xa *x) { int r = __sync_sub_and_fetch(&x->ref, 1); if (!r) { x->run = 0; if (x->q) AudioQueueStop(x->q, true); } return r; }
static H uint32_t x_reg(xa *x, void *c) { LK(x); for (int i = 0; i < 4; i++) if (!x->ecb[i]) { x->ecb[i] = c; break; } UL(x); return 0; }
static H void x_unreg(xa *x, void *c) { LK(x); for (int i = 0; i < 4; i++) if ((void *)x->ecb[i] == c) x->ecb[i] = 0; UL(x); }
static H uint32_t x_src(xa *x, voice **o, const uint8_t *w, uint32_t fl, float mr, void *cb, const uint8_t *sends, void *eff) { uint16_t f[8]; memcpy(f, w, 16); uint32_t rate, tag = f[0]; memcpy(&rate, w + 4, 4); if (tag == 0xfffe) tag = *(uint16_t *)(w + 24); if (tag != 1 && tag != 2 && tag != 3) { fprintf(stderr, "xaudio2: format %u not handled\n", tag); *o = 0; return 0x88960001u; }
    LK(x); voice *v = newv(x, 0, f[1], rate); v->vt = src_vt; v->tag = tag; v->al = f[6]; v->bits = f[7]; v->flags = fl; v->cb = cb; setdst(v, sends); UL(x); *o = v; return 0; }
static H uint32_t x_sub(xa *x, voice **o, uint32_t ch, uint32_t rate, uint32_t fl, uint32_t stage, const uint8_t *sends, void *eff) { LK(x); voice *v = newv(x, 1, ch, rate); v->vt = sub_vt; v->flags = fl; v->stage = stage; setdst(v, sends); UL(x); *o = v; return 0; }
static H uint32_t x_mst(xa *x, voice **o, uint32_t ch, uint32_t rate, uint32_t fl, void *dev, void *eff, uint32_t cat) { if (x->master) return 0x88960001u; LK(x); voice *v = newv(x, 2, ch ? ch : 2, rate ? rate : 48000); v->vt = mst_vt; x->master = v; UL(x); *o = v;
    if (!x->q) { AudioStreamBasicDescription d = {v->rate, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, 8, 1, 8, 2, 32, 0}; if (AudioQueueNewOutput(&d, xcb, x, NULL, NULL, 0, &x->q)) return 0x88960004u; for (int i = 0; i < 4; i++) { AudioQueueBufferRef b; AudioQueueAllocateBuffer(x->q, QN * 8, &b); memset(b->mAudioData, 0, b->mAudioDataByteSize = QN * 8); AudioQueueEnqueueBuffer(x->q, b, 0, NULL); } AudioQueueStart(x->q, NULL); fprintf(stderr, "xaudio2: sound out %u Hz, %u channels\n", v->rate, v->ch); } return 0; }
static H uint32_t x_start(xa *x) { x->run = 1; return 0; }
static H void x_stop(xa *x) { x->run = 0; }
static H void x_perf(xa *x, uint8_t *o) { memset(o, 0, 56); }
static H uint32_t x27_n(xa *x, uint32_t *n) { *n = 1; return 0; }
static H uint32_t x27_det(xa *x, uint32_t i, uint8_t *o) { if (i) return 0x80070057u; memset(o, 0, 1068); static const char s[] = "Mac speakers"; for (int k = 0; s[k]; k++) { ((uint16_t *)o)[k] = s[k]; ((uint16_t *)(o + 512))[k] = s[k]; } uint32_t role = 0xf; memcpy(o + 1024, &role, 4); uint8_t *m = mixfmt(); memcpy(o + 1028, m, 40); return 0; }
static void *x_vt[] = {UNK, F(x_reg), F(x_unreg), F(x_src), F(x_sub), F(x_mst), F(x_start), F(x_stop), F(s_ok), F(x_perf), F(s_ok)}, *x27_vt[] = {UNK, F(x27_n), F(x27_det), F(s_ok), F(x_reg), F(x_unreg), F(x_src), F(x_sub), F(x_mst), F(x_start), F(x_stop), F(s_ok), F(x_perf), F(s_ok)};
static xa *mkxa(int v27) { x_vt[2] = x27_vt[2] = F(x_rel); xa *x = calloc(1, sizeof *x); x->vt = v27 ? x27_vt : x_vt; x->v27 = v27; x->ref = 1; x->run = 1; pthread_mutex_init(&x->m, 0); return x; }
/* effects are accepted and not applied: the sound plays dry */
static void *fx_vt[] = {UNK, F(s_notimpl), F(s_notimpl), F(s_notimpl), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok)};
/* ---- X3DAudio */
#define V3(p, o) (float[3]){((const float *)((p) + (o)))[0], ((const float *)((p) + (o)))[1], ((const float *)((p) + (o)))[2]}
static float dot(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static H uint32_t x3_init(uint32_t mask, float speed, uint8_t *h) { memset(h, 0, 20); memcpy(h, &mask, 4); memcpy(h + 16, &speed, 4); return 0; }
static float curve(const uint8_t *c, float d, float def) { if (!c) return def; float *p; uint32_t n; memcpy(&p, c, 8); memcpy(&n, c + 8, 4); if (!n) return def; if (d <= p[0]) return p[1]; for (uint32_t i = 1; i < n; i++) if (d <= p[2 * i]) { float t = (d - p[2 * i - 2]) / (p[2 * i] - p[2 * i - 2] + 1e-9f); return p[2 * i - 1] + (p[2 * i + 1] - p[2 * i - 1]) * t; } return p[2 * n - 1]; }
static H void x3_calc(const uint8_t *h, const uint8_t *L, const uint8_t *E, uint32_t fl, uint8_t *o) { float sp; memcpy(&sp, h + 16, 4); if (sp <= 0) sp = 343.5f; float *lf = V3(L, 0), *lt = V3(L, 12), *lp = V3(L, 24), *lv = V3(L, 36), *ep = V3(E, 32), *ev = V3(E, 44), sc, ds; memcpy(&sc, E + 120, 4); memcpy(&ds, E + 124, 4);
    float r[3] = {lt[1] * lf[2] - lt[2] * lf[1], lt[2] * lf[0] - lt[0] * lf[2], lt[0] * lf[1] - lt[1] * lf[0]}, d[3] = {ep[0] - lp[0], ep[1] - lp[1], ep[2] - lp[2]}, D = sqrtf(dot(d, d)), n[3] = {0}; if (D > 1e-6f) for (int i = 0; i < 3; i++) n[i] = d[i] / D; float nd = sc > 0 ? D / sc : D, att; const uint8_t *vc, *lc, *rc; memcpy(&vc, E + 80, 8); memcpy(&lc, E + 96, 8); memcpy(&rc, E + 112, 8); att = curve(vc, nd, nd > 1 ? 1 / nd : 1);
    float x = dot(n, r), z = dot(n, lf); uint32_t s, t; memcpy(&s, o + 16, 4); memcpy(&t, o + 20, 4); float *m; memcpy(&m, o, 8); const float *az; memcpy(&az, E + 72, 8);
    if ((fl & 1) && m) for (uint32_t c = 0; c < s; c++) { float X = x; if (s > 1 && az) { float a = az[c]; X = x * cosf(a) + z * sinf(a); if (D < 1e-6f) X = sinf(a); } float a = (X + 1) * .25f * (float)M_PI, l = cosf(a) * att, rr = sinf(a) * att; for (uint32_t k = 0; k < t; k++) m[k * s + c] = 0; if (t == 1) m[c] = att; else if (t < 6) { float fr = t == 4 && z < 0 ? 0 : 1; int bk = fr ? 0 : 2; m[bk * s + c] = l; m[(bk + 1) * s + c] = rr; } else { int bk = z < 0 ? 4 : 0; m[bk * s + c] = l; m[(bk + 1) * s + c] = rr; } }
    float ld = 0, ed = 0, dop = 1; if (fl & 32) { ld = dot(lv, n); ed = dot(ev, n); float a = ds * ld, b = ds * ed; if (a > sp * .95f) a = sp * .95f; if (b < -sp * .95f) b = -sp * .95f; dop = (sp - a) / (sp + b); if (dop < .5f) dop = .5f; if (dop > 4) dop = 4; } float v[8] = {curve(lc, nd, nd < 1 ? 1 - .25f * nd : .75f), .75f, curve(rc, nd, nd < 1 ? 1 : 1 / nd), dop, 0, D, ed, ld}; float *of = (float *)(o + 24); if (fl & 2 || 1) of[0] = v[0]; of[1] = v[1]; of[2] = v[2]; if (fl & 32) of[3] = v[3]; of[4] = v[4]; of[5] = v[5]; of[6] = v[6]; of[7] = v[7]; }
#define NAT(dll, nm, fn, id) __attribute__((used, section("__DATA,w64nat"))) static const w64_native nr_##id = {dll, nm, (void *)fn};
static H uint32_t xa_create(void **o, uint32_t fl, uint32_t proc) { *o = mkxa(0); return 0; }
static H uint32_t fx_make(void **o) { *o = mk(fx_vt, sizeof(com)); return 0; }
static H uint32_t fx_make2(const void *clsid, void **o, const void *d, uint32_t n) { *o = mk(fx_vt, sizeof(com)); return 0; }
#define XD(DL, i) NAT(DL, "XAudio2Create", xa_create, a##i) NAT(DL, "XAudio2CreateWithVersionInfo", xa_create, b##i) NAT(DL, "#1", xa_create, c##i) NAT(DL, "CreateAudioReverb", fx_make, d##i) NAT(DL, "CreateAudioVolumeMeter", fx_make, e##i) NAT(DL, "CreateFX", fx_make2, f##i) NAT(DL, "X3DAudioInitialize", x3_init, g##i) NAT(DL, "X3DAudioCalculate", x3_calc, h##i)
XD("XAudio2_8.dll", 8) XD("XAudio2_9.dll", 9) XD("xaudio2_9redist.dll", 9r) NAT("X3DAudio1_7.dll", "X3DAudioInitialize", x3_init, x7a) NAT("X3DAudio1_7.dll", "X3DAudioCalculate", x3_calc, x7b) NAT("XAPOFX1_5.dll", "CreateFX", fx_make2, x15)
/* objects made by class id; 0 when the class is not one of ours */
/* The taskbar button (TaskbarList: ITaskbarList, 2, 3, 4). A program's progress (a copy, a download) shows as a
   percentage on its Dock icon, an error or a pause as "!"; tabs, thumbnail buttons and overlays have no Dock
   counterpart and succeed. */
static uint32_t tb_state;
#if TARGET_OS_IOS
static void tb_badge(NSString *s) { (void)s; }   /* no Dock tile on iOS/iPadOS */
#else
static void tb_badge(NSString *s) { [s retain]; dispatch_async(dispatch_get_main_queue(), ^{ NSApp.dockTile.badgeLabel = s; [s release]; }); }
#endif
static H uint32_t tb_prog(com *c, void *hw, uint64_t done, uint64_t total) { if ((tb_state == 2 || tb_state & 0xc) && total) tb_badge(tb_state & 0xc ? @"!" : [NSString stringWithFormat:@"%d%%", (int)(done * 100 / total)]); return 0; }
static H uint32_t tb_st(com *c, void *hw, uint32_t f) { tb_state = f; tb_badge(!f ? nil : f & 0xc ? @"!" : f == 1 ? @"\u2026" : nil); return 0; }
static void *tb_vt[] = {UNK, F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(tb_prog), F(tb_st), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok), F(s_ok)};
void *w64_game_object(const uint32_t *c) { switch (c[0]) { case 0x56fdf344: return mk(tb_vt, sizeof(com)); case 0xbcde0395: return mk(de_vt, sizeof(com)); case 0x5a508685: return mkxa(1); case 0xcac1105f: case 0x6a93130e: case 0xe48c5a3f: return mk(fx_vt, sizeof(com)); } return 0; }
