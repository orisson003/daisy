/* wpfgfx_cor3 (milcore): the transport between PresentationCore and the composition engine.

   PresentationCore's DUCE layer describes everything it shows as command packets (the MILCMD_* structs of WpfGfx's
   generated wgx_commands.h, each starting with its MILCMD type). It writes them into a channel, closes batches and
   commits them; resources live in a per-channel handle table that the client side keeps (CreateOrAddRefOnChannel,
   ReleaseOnChannel, DuplicateHandle) and that announces itself to the engine with MilCmdChannelCreateResource /
   DeleteResource / DuplicateHandle packets. This file is that client side, written from dotnet/wpf's
   core/uce/clientchannel.cpp and htmaster.cpp so the managed side sees the same answers:

   - a command is open between BeginCommand and EndCommand; any handle call or a second BeginCommand while one is open
     is WGXERR_UCE_MISSINGENDCOMMAND, Append/End without Begin is WGXERR_UCE_MISSINGBEGINCOMMAND, a packet shorter
     than its MILCMD type is WGXERR_UCE_MALFORMEDPACKET;
   - SendCommand(sendInSeparateBatch) puts that one packet in its own batch, closed at once, ahead of the open one;
   - a handle released to zero is not reused until the batch that deletes it has been committed (FlushChannelHandles),
     so the engine never sees a handle recycled inside the batch that freed it;
   - the channel reports ChannelMarshalTypeSameThread. MediaContext enters interlocked presentation (waiting for a
     Presented notification after every frame) only on a cross-thread channel, so it renders on its own clock here
     and nothing waits on a notification the engine does not send yet.

   Committed batches go to the engine (wpfgfx_draw.c: the server-side resources, drawing, presenting into the
   window) and, when DAISY_MIL_RECORD names a file, to the recorder. A recording
   is the real command stream of a real program; tools/milreplay.py prints it, and the renderer is built against
   recordings offline.

   Recording format (little-endian): "DAISYMIL" then u32 version (1), then records of
   {u32 kind, u32 channel, u32 length, u32 reserved, u64 nanoseconds} + payload padded to 4 bytes.
   A batch payload is a run of items {u32 size, packet bytes padded to 4}. Pointers inside packets (MILCMD_BITMAP_SOURCE)
   are written as they are: only meaningful in that run. */
#ifndef DAISY_W32
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "w64.h"

typedef int32_t HR;
#define E_POINTER_ ((HR)0x80004003)
#define E_INVALIDARG_ ((HR)0x80070057)
#define E_OUTOFMEMORY_ ((HR)0x8007000E)
#define E_UNEXPECTED_ ((HR)0x8000FFFF)
#define E_NOINTERFACE_ ((HR)0x80004002)
#define UCE_MALFORMED ((HR)0x88980403)
#define UCE_ILLEGALHANDLE ((HR)0x88980404)
#define UCE_MISSINGEND ((HR)0x88980411)
#define UCE_MISSINGBEGIN ((HR)0x88980412)

/* MILCMD values used here (dotnet/wpf release/8.0 wgx_command_types.h) */
enum { CMD_SYNCFLUSH = 0x01, CMD_CREATERESOURCE = 0x07, CMD_DELETERESOURCE = 0x08, CMD_DUPLICATEHANDLE = 0x09, CMD_BITMAPSOURCE = 0x0c };
/* recording kinds */
enum { R_VERSION = 1, R_CONNECT, R_CHANNEL, R_DESTROY, R_BATCH, R_SYNCFLUSH, R_ATTACH, R_DETACH, R_NOTIFYWND, R_PRESENT };

/* ---------------------------------------------------------------- the composition-engine lock (recursive: the
   managed side takes it around calls that take it again) */
static pthread_mutex_t g_eng, g_media, g_rec = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void init_locks(void) {
    pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_eng, &a); pthread_mutex_init(&g_media, &a); pthread_mutexattr_destroy(&a);
}
static void eng_lock(void) { pthread_once(&g_once, init_locks); pthread_mutex_lock(&g_eng); }
static void eng_unlock(void) { pthread_mutex_unlock(&g_eng); }
/* the same lock for the engine in wpfgfx_draw.c (plain functions: the W64 exports are static in a game build) */
void wpfgfx_lock(void) { eng_lock(); }
void wpfgfx_unlock(void) { eng_unlock(); }
W64(wpfgfx_cor3, MilCompositionEngine_EnterCompositionEngineLock, void, void) { eng_lock(); }
W64(wpfgfx_cor3, MilCompositionEngine_ExitCompositionEngineLock, void, void) { eng_unlock(); }
W64(wpfgfx_cor3, MilCompositionEngine_EnterMediaSystemLock, void, void) { pthread_once(&g_once, init_locks); pthread_mutex_lock(&g_media); }
W64(wpfgfx_cor3, MilCompositionEngine_ExitMediaSystemLock, void, void) { pthread_mutex_unlock(&g_media); }

/* ---------------------------------------------------------------- recorder */
static FILE *g_rf; static int g_rstate; static uint64_t g_rbytes, g_rmax;   /* rstate: 0 not looked, 1 on, -1 off */
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
/* bounded: a recording stops at DAISY_MIL_RECORD_MAX bytes (default 256 MB) and says so once */
static void rec(uint32_t kind, uint32_t chan, const void *a, uint32_t na, const void *b, uint32_t nb) {
    pthread_mutex_lock(&g_rec);
    if (!g_rstate) {
        const char *p = getenv("DAISY_MIL_RECORD"), *m = getenv("DAISY_MIL_RECORD_MAX");
        g_rmax = m ? strtoull(m, 0, 10) : 256ull << 20;
        g_rf = p && *p ? fopen(p, "wb") : 0; g_rstate = g_rf ? 1 : -1;
        if (p && *p && !g_rf) fprintf(stderr, "wpfgfx: DAISY_MIL_RECORD=%s cannot be opened; not recording\n", p);
        if (g_rf) { uint32_t v = 1; fwrite("DAISYMIL", 1, 8, g_rf); fwrite(&v, 4, 1, g_rf); g_rbytes = 12; }
    }
    if (g_rstate == 1) {
        uint32_t n = na + nb, pad = (4 - n % 4) % 4, h[4] = {kind, chan, n, 0}; uint64_t t = now_ns(); static const uint8_t z[4];
        if (g_rbytes + 24 + n + pad > g_rmax) {
            fprintf(stderr, "wpfgfx: recording stopped at %llu bytes (DAISY_MIL_RECORD_MAX)\n", (unsigned long long)g_rbytes);
            fclose(g_rf); g_rf = 0; g_rstate = -1;
        } else {
            fwrite(h, 4, 4, g_rf); fwrite(&t, 8, 1, g_rf);
            if (na) fwrite(a, 1, na, g_rf);
            if (nb) fwrite(b, 1, nb, g_rf);
            fwrite(z, 1, pad, g_rf); fflush(g_rf); g_rbytes += 24 + n + pad;
        }
    }
    pthread_mutex_unlock(&g_rec);
}
/* a record from the engine (the font behind a glyph run, so a replay can find it again) */
void wpfgfx_record(uint32_t kind, uint32_t ch, const void *p, uint32_t n) { rec(kind, ch, p, n, 0, 0); }
/* for the selftest: close the recording so the next record opens DAISY_MIL_RECORD again */
void wpfgfx_record_reset(void) { pthread_mutex_lock(&g_rec); if (g_rf) fclose(g_rf); g_rf = 0; g_rstate = 0; pthread_mutex_unlock(&g_rec); }

/* ---------------------------------------------------------------- connection, channels */
typedef struct { uint8_t *p; uint32_t n, cap, freehead; } batch;          /* freehead: handles this batch deletes */
typedef struct { uint32_t type; int32_t refs; uint32_t next; } hent;      /* type 0: an empty slot */
typedef struct { uint32_t type, reserved; uint8_t data[48]; } msg;         /* MIL_MESSAGE as WPF reads it (DUCE.MilMessage.Message, 56 bytes) */
typedef struct mconn { uint32_t id; int sync; } mconn;
typedef struct mchan {
    uint32_t id; mconn *conn; int open;
    hent *h; uint32_t nh, reuse, pendfree;      /* reuse: handles free to hand out; pendfree: freed in the open batch */
    batch cur; uint32_t item;                    /* item: offset of the open command's size word */
    batch *closed; uint32_t nclosed, capclosed;
    void *hwnd; uint32_t wmsg;
    msg q[64]; uint32_t qh, qn; pthread_mutex_t qm; pthread_cond_t qc;
} mchan;
static uint32_t g_ids;
static mchan *g_chans[256];                       /* by id, for DuplicateHandle's target and the engine */

W64(wpfgfx_cor3, MilVersionCheck, HR, uint32_t v) { rec(R_VERSION, 0, &v, 4, 0, 0); return 0; }   /* the one milcore there is */
W64(wpfgfx_cor3, MilCompositionEngine_InitializePartitionManager, HR, int32_t prio) { return 0; }
W64(wpfgfx_cor3, MilCompositionEngine_DeinitializePartitionManager, HR, void) { return 0; }
W64(wpfgfx_cor3, WgxConnection_ShouldForceSoftwareForGraphicsStreamClient, int32_t, void) { return 0; }
W64(wpfgfx_cor3, WgxConnection_Create, HR, int32_t sync, mconn **o) {
    if (!o) return E_POINTER_;
    mconn *c = calloc(1, sizeof *c); if (!c) return E_OUTOFMEMORY_;
    eng_lock(); c->id = ++g_ids; eng_unlock(); c->sync = sync != 0;
    uint32_t s = (uint32_t)c->sync; rec(R_CONNECT, c->id, &s, 4, 0, 0);
    *o = c; return 0;
}
W64(wpfgfx_cor3, WgxConnection_Disconnect, HR, mconn *c) { if (!c) return E_POINTER_; free(c); return 0; }
W64(wpfgfx_cor3, WgxConnection_SameThreadPresent, HR, mconn *c) { if (!c) return E_POINTER_; rec(R_PRESENT, c->id, 0, 0, 0, 0); return 0; }

W64(wpfgfx_cor3, MilConnection_CreateChannel, HR, mconn *c, mchan *ref, mchan **o) {
    if (!o || !c) return E_POINTER_;
    *o = 0;
    mchan *ch = calloc(1, sizeof *ch); if (!ch) return E_OUTOFMEMORY_;
    eng_lock();
    uint32_t id = 0; for (uint32_t i = 1; i < 256; i++) if (!g_chans[i]) { id = i; break; }
    if (id) g_chans[id] = ch;
    eng_unlock();
    if (!id) { free(ch); return E_OUTOFMEMORY_; }
    ch->id = id; ch->conn = c; pthread_mutex_init(&ch->qm, 0); pthread_cond_init(&ch->qc, 0);
    uint32_t r[2] = {c->id, ref ? ref->id : 0}; rec(R_CHANNEL, id, r, 8, 0, 0);
    *o = ch; return 0;
}
void wpfgfx_engine_channel_gone(uint32_t ch);
W64(wpfgfx_cor3, MilConnection_DestroyChannel, HR, mchan *ch) {
    if (!ch) return E_POINTER_;
    rec(R_DESTROY, ch->id, 0, 0, 0, 0);
    eng_lock(); g_chans[ch->id] = 0; eng_unlock();
    wpfgfx_engine_channel_gone(ch->id);
    for (uint32_t i = 0; i < ch->nclosed; i++) free(ch->closed[i].p);
    free(ch->closed); free(ch->cur.p); free(ch->h);
    pthread_mutex_destroy(&ch->qm); pthread_cond_destroy(&ch->qc); free(ch); return 0;
}
W64(wpfgfx_cor3, MilChannel_GetMarshalType, HR, mchan *ch, int32_t *t) {
    if (!ch || !t) return E_POINTER_;
    *t = 1; return 0;   /* ChannelMarshalTypeSameThread: see the top of the file */
}
W64(wpfgfx_cor3, MilChannel_SetNotificationWindow, HR, mchan *ch, void *hwnd, uint32_t m) {
    if (!ch) return E_POINTER_;
    pthread_mutex_lock(&ch->qm); ch->hwnd = hwnd; ch->wmsg = m; pthread_mutex_unlock(&ch->qm);
    uint64_t r[2] = {(uint64_t)(uintptr_t)hwnd, m}; rec(R_NOTIFYWND, ch->id, r, 16, 0, 0); return 0;
}

/* ---------------------------------------------------------------- batches */
static HR grow(batch *b, uint32_t more) {
    if ((uint64_t)b->n + more > 0x7fffffff) return E_OUTOFMEMORY_;
    if (b->n + more <= b->cap) return 0;
    uint32_t c = b->cap ? b->cap : 4096; while (c < b->n + more) c *= 2;
    uint8_t *p = realloc(b->p, c); if (!p) return E_OUTOFMEMORY_;
    b->p = p; b->cap = c; return 0;
}
static HR put(batch *b, const void *d, uint32_t n) { HR hr = grow(b, n); if (hr) return hr; memcpy(b->p + b->n, d, n); b->n += n; return 0; }
static HR begin(mchan *ch, const void *d, uint32_t n, uint32_t extra) {
    if (ch->open) return UCE_MISSINGEND;
    if (n < 4 || !d) return UCE_MALFORMED;
    HR hr = grow(&ch->cur, 4 + n + extra + 3); if (hr) return hr;
    ch->item = ch->cur.n; uint32_t z = 0; put(&ch->cur, &z, 4); put(&ch->cur, d, n);
    ch->open = 1; return 0;
}
static HR end(mchan *ch) {
    if (!ch->open) return UCE_MISSINGBEGIN;
    uint32_t sz = ch->cur.n - ch->item - 4; memcpy(ch->cur.p + ch->item, &sz, 4);
    static const uint8_t z[4]; put(&ch->cur, z, (4 - sz % 4) % 4);
    ch->open = 0; return 0;
}
static HR close_batch(mchan *ch) {
    if (!ch->cur.n) return 0;
    if (ch->open) return UCE_MISSINGEND;
    if (ch->nclosed == ch->capclosed) {
        uint32_t c = ch->capclosed ? ch->capclosed * 2 : 8; batch *b = realloc(ch->closed, c * sizeof *b);
        if (!b) return E_OUTOFMEMORY_;
        ch->closed = b; ch->capclosed = c;
    }
    ch->cur.freehead = ch->pendfree; ch->pendfree = 0;
    ch->closed[ch->nclosed++] = ch->cur; memset(&ch->cur, 0, sizeof ch->cur); return 0;
}
static HR send(mchan *ch, const void *d, uint32_t n, int separate) {
    batch keep = {0}; uint32_t keepfree = 0; HR hr;
    if (separate) { keep = ch->cur; keepfree = ch->pendfree; memset(&ch->cur, 0, sizeof ch->cur); ch->pendfree = 0; }
    if (!(hr = begin(ch, d, n, 0))) hr = end(ch);
    if (separate) { HR h2 = close_batch(ch); if (!hr) hr = h2; free(ch->cur.p); ch->cur = keep; ch->pendfree = keepfree; }
    return hr;
}
void wpfgfx_engine_batch(uint32_t ch, const uint8_t *p, uint32_t n);
static HR commit(mchan *ch) {
    for (uint32_t i = 0; i < ch->nclosed; i++) {
        batch *b = &ch->closed[i];
        rec(R_BATCH, ch->id, b->p, b->n, 0, 0);
        wpfgfx_engine_batch(ch->id, b->p, b->n);
        eng_lock();
        for (uint32_t h = b->freehead; h; ) { uint32_t nx = ch->h[h].next; ch->h[h].type = 0; ch->h[h].next = ch->reuse; ch->reuse = h; h = nx; }
        eng_unlock();
        free(b->p);
    }
    ch->nclosed = 0; return 0;
}
#define CHK(ch) do { if (!(ch)) return E_POINTER_; } while (0)
W64(wpfgfx_cor3, MilChannel_BeginCommand, HR, mchan *ch, const void *d, uint32_t n, uint32_t extra) { CHK(ch); return begin(ch, d, n, extra); }
W64(wpfgfx_cor3, MilChannel_AppendCommandData, HR, mchan *ch, const void *d, uint32_t n) {
    CHK(ch);
    if (!ch->open) return UCE_MISSINGBEGIN;
    if (!d && n) return E_INVALIDARG_;
    return put(&ch->cur, d, n);
}
W64(wpfgfx_cor3, MilChannel_EndCommand, HR, mchan *ch) { CHK(ch); return end(ch); }
W64(wpfgfx_cor3, MilResource_SendCommand, HR, const void *d, uint32_t n, int32_t separate, mchan *ch) {
    CHK(ch);
    if (!d && n) return E_INVALIDARG_;
    return send(ch, d, n, (separate & 0xff) != 0);   /* a C# bool: one byte */
}
W64(wpfgfx_cor3, MilChannel_CloseBatch, HR, mchan *ch) { CHK(ch); return close_batch(ch); }
W64(wpfgfx_cor3, MilChannel_CommitChannel, HR, mchan *ch) { CHK(ch); return commit(ch); }
/* the managed side's SyncFlush returns when the engine has processed everything sent: the engine here processes a
   batch inside Commit, so closing and committing is the whole flush */
W64(wpfgfx_cor3, MilComposition_SyncFlush, HR, mchan *ch) {
    CHK(ch);
    uint32_t c = CMD_SYNCFLUSH; HR hr = send(ch, &c, 4, 0);
    if (!hr) hr = close_batch(ch);
    if (!hr) hr = commit(ch);
    rec(R_SYNCFLUSH, ch->id, 0, 0, 0, 0); return hr;
}

/* ---------------------------------------------------------------- handle table */
static HR new_handle(mchan *ch, uint32_t type, uint32_t *o) {
    uint32_t h = ch->reuse;
    if (h) ch->reuse = ch->h[h].next;
    else {
        if (ch->nh % 256 == 0) { hent *n = realloc(ch->h, (ch->nh + 256 + 1) * sizeof *n); if (!n) return E_OUTOFMEMORY_; ch->h = n; }
        if (!ch->nh) ch->nh = 1;   /* handle 0 is HMIL_RESOURCE_NULL */
        h = ch->nh++;
    }
    ch->h[h] = (hent){type, 1, 0}; *o = h; return 0;
}
static hent *entry(mchan *ch, uint32_t h) { return h && h < ch->nh && ch->h[h].type ? &ch->h[h] : 0; }
W64(wpfgfx_cor3, MilResource_CreateOrAddRefOnChannel, HR, mchan *ch, uint32_t type, uint32_t *ph) {
    CHK(ch);
    if (!ph) return E_POINTER_;
    if (ch->open) return UCE_MISSINGEND;
    eng_lock(); HR hr = 0;
    if (!*ph) {
        uint32_t h;
        if (!type) hr = E_INVALIDARG_;
        else if (!(hr = new_handle(ch, type, &h))) {
            uint32_t c[3] = {CMD_CREATERESOURCE, h, type};
            if ((hr = send(ch, c, 12, 0))) { ch->h[h].type = 0; ch->h[h].next = ch->reuse; ch->reuse = h; }
            else *ph = h;
        }
    } else { hent *e = entry(ch, *ph); if (e) e->refs++; else hr = UCE_ILLEGALHANDLE; }
    eng_unlock(); return hr;
}
W64(wpfgfx_cor3, MilResource_ReleaseOnChannel, HR, mchan *ch, uint32_t h, int32_t *deleted) {
    CHK(ch);
    if (ch->open) return UCE_MISSINGEND;
    if (deleted) *deleted = 0;
    eng_lock(); HR hr = 0; hent *e = entry(ch, h);
    if (!e || e->refs <= 0) hr = E_UNEXPECTED_;   /* released more often than it was taken */
    else if (e->refs == 1) {
        uint32_t c[3] = {CMD_DELETERESOURCE, h, e->type};
        if (!(hr = send(ch, c, 12, 0))) { e->refs = 0; e->next = ch->pendfree; ch->pendfree = h; if (deleted) *deleted = 1; }
    } else e->refs--;
    eng_unlock(); return hr;
}
W64(wpfgfx_cor3, MilResource_GetRefCountOnChannel, HR, mchan *ch, uint32_t h, uint32_t *n) {
    CHK(ch);
    if (ch->open) return UCE_MISSINGEND;
    eng_lock(); hent *e = h && h < ch->nh ? &ch->h[h] : 0; HR hr = 0;
    if (!e || e->refs < 0) hr = E_UNEXPECTED_;
    else if (n) *n = e->type ? (uint32_t)e->refs : 0;
    eng_unlock(); return hr;
}
W64(wpfgfx_cor3, MilResource_DuplicateHandle, HR, mchan *src, uint32_t h, mchan *dst, uint32_t *o) {
    CHK(src); CHK(dst);
    if (!o) return E_POINTER_;
    if (src->open) return UCE_MISSINGEND;
    if (src->conn != dst->conn) return E_INVALIDARG_;
    eng_lock(); HR hr; hent *e = entry(src, h); uint32_t d = 0;
    if (!e) hr = UCE_ILLEGALHANDLE;
    else if (!(hr = new_handle(dst, e->type, &d))) {
        uint32_t c[4] = {CMD_DUPLICATEHANDLE, h, dst->id, d};
        if ((hr = send(src, c, 16, 0))) { dst->h[d].type = 0; dst->h[d].next = dst->reuse; dst->reuse = d; }
        else *o = d;
    }
    eng_unlock(); return hr;
}
/* MILCMD_BITMAP_SOURCE {Type, Handle, IWICBitmapSource *}: the engine owns the reference this takes */
W64(wpfgfx_cor3, MilResource_SendCommandBitmapSource, HR, uint32_t h, void *src, mchan *ch) {
    CHK(ch);
    if (!src) return E_POINTER_;
    GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))(*(void ***)src)[1]), 1, src);
    struct { uint32_t type, h; void *p; } c = {CMD_BITMAPSOURCE, h, src};
    HR hr = send(ch, &c, sizeof c, 0);
    if (hr) GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))(*(void ***)src)[2]), 1, src);
    return hr;
}
/* Windows wraps the source in a CWICWrapperBitmap that the engine can read from its own thread; WIC objects here are
   thread-safe for reading, so the wrapper is the source itself with one more reference */
W64(wpfgfx_cor3, MilResource_CreateCWICWrapperBitmap, HR, void *src, void **o) {
    if (!src || !o) return E_POINTER_;
    GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))(*(void ***)src)[1]), 1, src);
    *o = src; return 0;
}

/* ---------------------------------------------------------------- notifications back to the managed side */
/* queue a message for PeekNextMessage and wake the notification window, as the engine's back channel does */
void wpfgfx_post(uint32_t chid, uint32_t type, const void *data, uint32_t n) {
    eng_lock(); mchan *ch = chid < 256 ? g_chans[chid] : 0; eng_unlock();
    if (!ch) return;
    pthread_mutex_lock(&ch->qm);
    if (ch->qn < 64) {
        msg *m = &ch->q[(ch->qh + ch->qn++) % 64]; memset(m, 0, sizeof *m); m->type = type;
        memcpy(m->data, data, n > sizeof m->data ? sizeof m->data : n);
    }
    void *hwnd = ch->hwnd; uint32_t wm = ch->wmsg;
    pthread_cond_broadcast(&ch->qc); pthread_mutex_unlock(&ch->qm);
    if (hwnd) {
        void *w64_native_fn(const char *, const char *);
        WINAPI64 int32_t (*post)(void *, uint32_t, uintptr_t, intptr_t) = w64_native_fn("user32.dll", "PostMessageW");
        if (post) GCALL(int32_t, post, 4, hwnd, wm, 0, 0);
    }
}
W64(wpfgfx_cor3, MilComposition_PeekNextMessage, HR, mchan *ch, void *out, size_t n, int32_t *got) {
    if (!ch || !out || !got) return E_POINTER_;
    if (n < 8) return E_INVALIDARG_;
    pthread_mutex_lock(&ch->qm);
    *got = ch->qn > 0;
    if (ch->qn) {
        memset(out, 0, n); memcpy(out, &ch->q[ch->qh], n < sizeof(msg) ? n : sizeof(msg));
        ch->qh = (ch->qh + 1) % 64; ch->qn--;
    }
    pthread_mutex_unlock(&ch->qm); return 0;
}
/* WAIT_OBJECT_0 + nCount when a message is there (the channel's own event comes after the caller's handles),
   WAIT_TIMEOUT 0x102 otherwise. The caller's own handles are not waited on yet: only the interlocked
   (cross-thread) path calls this, and this channel is same-thread */
W64(wpfgfx_cor3, MilComposition_WaitForNextMessage, HR, mchan *ch, int32_t count, void **hs, int32_t all, uint32_t ms, int32_t *ret) {
    if (!ch || !ret) return E_POINTER_;
    pthread_mutex_lock(&ch->qm);
    if (!ch->qn && ms) {
        struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
        uint64_t ns = ms == 0xffffffffu ? 3600ull * 1000000000u : (uint64_t)ms * 1000000u;   /* INFINITE, bounded to an hour */
        t.tv_sec += (time_t)(ns / 1000000000u); t.tv_nsec += (long)(ns % 1000000000u);
        if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
        while (!ch->qn && pthread_cond_timedwait(&ch->qc, &ch->qm, &t) == 0) ;
    }
    *ret = ch->qn ? count : 0x102;
    pthread_mutex_unlock(&ch->qm); return 0;
}

/* ---------------------------------------------------------------- windows the engine draws into */
W64(wpfgfx_cor3, MilVisualTarget_AttachToHwnd, HR, void *hwnd) { uint64_t r[2] = {1, (uint64_t)(uintptr_t)hwnd}; rec(R_ATTACH, 0, r, 16, 0, 0); return 0; }
W64(wpfgfx_cor3, MilVisualTarget_DetachFromHwnd, HR, void *hwnd) { uint64_t r[2] = {1, (uint64_t)(uintptr_t)hwnd}; rec(R_DETACH, 0, r, 16, 0, 0); return 0; }
W64(wpfgfx_cor3, MilContent_AttachToHwnd, HR, void *hwnd) { uint64_t r[2] = {2, (uint64_t)(uintptr_t)hwnd}; rec(R_ATTACH, 0, r, 16, 0, 0); return 0; }
W64(wpfgfx_cor3, MilContent_DetachFromHwnd, HR, void *hwnd) { uint64_t r[2] = {2, (uint64_t)(uintptr_t)hwnd}; rec(R_DETACH, 0, r, 16, 0, 0); return 0; }

/* ---------------------------------------------------------------- small exports on the start-up path */
static int g_softonly;
W64(wpfgfx_cor3, RenderOptions_ForceSoftwareRenderingModeForProcess, void, int32_t f) { g_softonly = (f & 0xff) != 0; }
W64(wpfgfx_cor3, RenderOptions_IsSoftwareRenderingForcedForProcess, int32_t, void) { return g_softonly; }
W64(wpfgfx_cor3, RenderOptions_EnableHardwareAccelerationInRdp, void, int32_t v) { }
W64(wpfgfx_cor3, WpfGfx_SetDisableBoundsCheckProtection, void, int32_t v) { }
W64(wpfgfx_cor3, MILUpdateSystemParametersInfo, HR, void) { return 0; }
W64(wpfgfx_cor3, GetNextPerfElementId, int64_t, void) { static int64_t n; return __atomic_add_fetch(&n, 1, __ATOMIC_SEQ_CST); }
/* a reverse P/Invoke here is already a plain function pointer */
W64(wpfgfx_cor3, MilCreateReversePInvokeWrapper, HR, void *fn, void **o) { if (!o) return E_POINTER_; *o = fn; return 0; }
W64(wpfgfx_cor3, MilReleasePInvokePtrBlocking, void, void *w) { }

/* MILCreateEventProxy: a COM object around WPF's EventProxyDescriptor {pfnDispose, pfnRaiseEvent, GCHandle}; the
   engine raises events through it (media, later), and its last Release calls pfnDispose once */
typedef struct { void *dispose, *raise, *handle; } edesc;
typedef struct { void **vt; int32_t ref; edesc d; } eproxy;
static WINAPI64 HR ep_qi(eproxy *t, const uint8_t *iid, void **o) {
    static const uint8_t unk[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
    if (!o) return E_POINTER_;
    *o = 0; if (!iid || memcmp(iid, unk, 16)) return E_NOINTERFACE_;
    __atomic_add_fetch(&t->ref, 1, __ATOMIC_SEQ_CST); *o = t; return 0;
}
static WINAPI64 uint32_t ep_addref(eproxy *t) { return (uint32_t)__atomic_add_fetch(&t->ref, 1, __ATOMIC_SEQ_CST); }
static WINAPI64 uint32_t ep_release(eproxy *t) {
    int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST);
    if (!r) { if (t->d.dispose) GCALL(int, ((WINAPI64 void (*)(edesc *))t->d.dispose), 1, &t->d); free(t); }
    return (uint32_t)r;
}
static void *ep_vt[] = {ep_qi, ep_addref, ep_release};
W64(wpfgfx_cor3, MILCreateEventProxy, HR, const edesc *d, void **o) {
    if (!o) return E_POINTER_;
    *o = 0;
    if (!d || !d->dispose || !d->raise) return E_INVALIDARG_;
    eproxy *p = calloc(1, sizeof *p); if (!p) return E_OUTOFMEMORY_;
    p->vt = ep_vt; p->ref = 1; p->d = *d; *o = p; return 0;
}
/* the engine raising one: pfnRaiseEvent(&descriptor, bytes, count) */
HR wpfgfx_raise_event(void *proxy, const void *b, uint32_t n) {
    eproxy *p = proxy; if (!p || !p->d.raise) return E_POINTER_;
    return GCALL(HR, ((WINAPI64 HR (*)(edesc *, const void *, uint32_t))p->d.raise), 3, &p->d, b, n);
}

/* the engine (wpfgfx_draw.c) keeps the server-side resources and draws them */
uint32_t wpfgfx_channel_id(void *ch) { return ch ? ((mchan *)ch)->id : 0; }
#endif
