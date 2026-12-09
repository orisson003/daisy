/* wpfgfx_cor3.dll (WPF's milcore): the first exports, the ones WPF's imaging needs before the composition engine.

   MILAddRef / MILRelease / MILQueryInterface: WPF's SafeMILHandle releases every native object it holds (WIC sources,
   decoders, palettes, streams) through these three, so they are plain IUnknown calls through the vtable.

   MILCreateStreamFromStreamDescriptor: how WPF hands a .NET Stream to WIC. PresentationCore's StreamAsIStream fills a
   StreamDescriptor (fourteen callbacks, then a GCHandle) and passes it by reference; the marshalled copy lives only for
   the call, so the stream keeps its own copy, exactly as milcore's CManagedStream does, and passes a pointer to that
   copy back into every callback (the managed side finds its Stream through the GCHandle in it). The last Release
   calls pfnDispose once, which frees the GCHandle.

   The composition engine (channels, resources, HwndTarget) comes next in this file: see docs/WPF.md. */
#ifndef DAISY_W32
#include <stdlib.h>
#include <string.h>
#include "w64.h"

typedef int32_t HR;
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } mguid;
#define VT(o, i) ((*(void ***)(o))[i])
#define E_NOINTERFACE_ ((HR)0x80004002)
#define E_POINTER_ ((HR)0x80004003)
#define E_OUTOFMEMORY_ ((HR)0x8007000E)
#define E_INVALIDARG_ ((HR)0x80070057)

W64(wpfgfx_cor3, MILAddRef, uint32_t, void *o) { return o ? GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))VT(o, 1)), 1, o) : 0; }
W64(wpfgfx_cor3, MILRelease, uint32_t, void *o) { return o ? GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))VT(o, 2)), 1, o) : 0; }
W64(wpfgfx_cor3, MILQueryInterface, HR, void *o, const mguid *iid, void **out) {
    if (!o) return E_POINTER_;
    return GCALL(HR, ((WINAPI64 HR (*)(void *, const mguid *, void **))VT(o, 0)), 3, o, iid, out);
}

/* System.Windows.Media.StreamDescriptor, field for field */
typedef struct {
    void *dispose, *read, *seek, *stat, *write, *copyto, *setsize, *commit, *revert, *lockregion, *unlockregion, *clone,
         *canwrite, *canseek;
    void *handle;
} sdesc;
typedef struct { void **vt; int32_t ref; sdesc sd; } mstm;

static const mguid IID_IUnknown_ = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const mguid IID_IStream_ = {0x0c, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const mguid IID_ISeqStream = {0x0c733a30, 0x2a1c, 0x11ce, {0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3a}};

static WINAPI64 HR ms_qi(mstm *t, const mguid *iid, void **o) {
    if (!o) return E_POINTER_;
    *o = 0;
    if (!iid || (memcmp(iid, &IID_IUnknown_, 16) && memcmp(iid, &IID_IStream_, 16) && memcmp(iid, &IID_ISeqStream, 16))) return E_NOINTERFACE_;
    __atomic_add_fetch(&t->ref, 1, __ATOMIC_SEQ_CST); *o = t; return 0;
}
static WINAPI64 uint32_t ms_addref(mstm *t) { return (uint32_t)__atomic_add_fetch(&t->ref, 1, __ATOMIC_SEQ_CST); }
static WINAPI64 uint32_t ms_release(mstm *t) {
    int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST);
    if (!r) {
        if (t->sd.dispose) GCALL(int, ((WINAPI64 void (*)(sdesc *))t->sd.dispose), 1, &t->sd);
        free(t);
    }
    return (uint32_t)r;
}
/* each IStream method is the descriptor's callback with the descriptor in front of the same arguments */
#define CB(f, n, sig, ...) { if (!t->sd.f) return (HR)0x80004001; return GCALL(HR, ((WINAPI64 HR (*)sig)t->sd.f), n, &t->sd, __VA_ARGS__); }
static WINAPI64 HR ms_read(mstm *t, void *b, uint32_t n, uint32_t *got) {
    uint32_t g = 0; HR hr;
    if (!t->sd.read) return (HR)0x80004001;
    hr = GCALL(HR, ((WINAPI64 HR (*)(sdesc *, void *, uint32_t, uint32_t *))t->sd.read), 4, &t->sd, b, n, &g);
    if (got) *got = g;   /* IStream allows a null count; the managed callback does not */
    return hr;
}
static WINAPI64 HR ms_write(mstm *t, const void *b, uint32_t n, uint32_t *put) {
    uint32_t g = 0; HR hr;
    if (!t->sd.write) return (HR)0x80004001;
    hr = GCALL(HR, ((WINAPI64 HR (*)(sdesc *, const void *, uint32_t, uint32_t *))t->sd.write), 4, &t->sd, b, n, &g);
    if (put) *put = g;
    return hr;
}
static WINAPI64 HR ms_seek(mstm *t, int64_t off, uint32_t origin, uint64_t *np) CB(seek, 4, (sdesc *, int64_t, uint32_t, uint64_t *), off, origin, np)
static WINAPI64 HR ms_setsize(mstm *t, uint64_t n) CB(setsize, 2, (sdesc *, uint64_t), n)
static WINAPI64 HR ms_copyto(mstm *t, void *to, uint64_t n, uint64_t *rd, uint64_t *wr) CB(copyto, 5, (sdesc *, void *, uint64_t, uint64_t *, uint64_t *), to, n, rd, wr)
static WINAPI64 HR ms_commit(mstm *t, uint32_t fl) CB(commit, 2, (sdesc *, uint32_t), fl)
static WINAPI64 HR ms_revert(mstm *t) { if (!t->sd.revert) return (HR)0x80004001; return GCALL(HR, ((WINAPI64 HR (*)(sdesc *))t->sd.revert), 1, &t->sd); }
static WINAPI64 HR ms_lock(mstm *t, uint64_t off, uint64_t n, uint32_t ty) CB(lockregion, 4, (sdesc *, uint64_t, uint64_t, uint32_t), off, n, ty)
static WINAPI64 HR ms_unlock(mstm *t, uint64_t off, uint64_t n, uint32_t ty) CB(unlockregion, 4, (sdesc *, uint64_t, uint64_t, uint32_t), off, n, ty)
static WINAPI64 HR ms_stat(mstm *t, void *st, uint32_t fl) CB(stat, 3, (sdesc *, void *, uint32_t), st, fl)
static WINAPI64 HR ms_clone(mstm *t, void **o) CB(clone, 2, (sdesc *, void **), o)
static void *ms_vt[] = {ms_qi, ms_addref, ms_release, ms_read, ms_write, ms_seek, ms_setsize, ms_copyto, ms_commit, ms_revert,
    ms_lock, ms_unlock, ms_stat, ms_clone};

W64(wpfgfx_cor3, MILCreateStreamFromStreamDescriptor, HR, const sdesc *sd, void **out) {
    if (!out) return E_POINTER_;
    *out = 0;
    if (!sd || !sd->read || !sd->dispose) return E_INVALIDARG_;
    mstm *s = calloc(1, sizeof *s); if (!s) return E_OUTOFMEMORY_;
    s->vt = ms_vt; s->ref = 1; s->sd = *sd; *out = s; return 0;
}
#endif
