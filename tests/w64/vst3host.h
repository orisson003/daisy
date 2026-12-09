/* A Windows VST 3 plug-in in the 64-bit helper (tests/w64/plug_main.c). The helper's protocol with its shims is VST 2
   shaped (m32/shim/plughost.h: indexed parameters 0..1, MIDI events, a chunk, an editor in a window); this hosts the
   VST 3 plug-in and answers that protocol for it, so the shims (VST 3, VST 2, AU) are the same for every plug-in.

   The plug-in's interfaces are Windows COM: Windows UID byte order and the Windows calling convention, which the
   helper's WINAPI64 gives (ms_abi on Intel; on Apple silicon the plug-in is lifted and its methods have native
   entries, and the methods below, marked WINAPI64, get entries the plug-in can call: tools/a64thunks.py). The
   VST 3 C API (m32/shim/vst3_c_api.h, Steinberg, BSD-style) is read in its Windows form.

   What it does: GetPluginFactory (after InitDll), the first audio effect class, its component and its controller
   (a separate class connected through IConnectionPoint, or the component itself), the component's state handed to
   the controller, 32-bit processing with the main audio buses, parameters by index (the controller's order), MIDI
   notes as VST 3 note events, the host's transport as the process context, state = component + controller streams,
   the editor as an "HWND" view in the window the helper gives. */
#pragma once
#include <math.h>
#define _WIN32 1
#define __stdcall WINAPI64
#include "m32/shim/vst3_c_api.h"
#undef __stdcall
#undef _WIN32

typedef Steinberg_tresult v3res;
#define V3OK Steinberg_kResultOk
static int v3same(const void *a, const void *b) { return memcmp(a, b, 16) == 0; }
static int v3log(void) { static int on = -1; if (on < 0) on = getenv("M32_TRACE") != NULL; return on; }

/* ---------------------------------------------------------------- host objects the plug-in calls */
typedef struct { void *vt; int refs; } v3obj;
static uint32_t WINAPI64 v3_addref(void *t) { return (uint32_t)++((v3obj *)t)->refs; }
static uint32_t WINAPI64 v3_release_keep(void *t) { int r = --((v3obj *)t)->refs; return r < 0 ? 0 : (uint32_t)r; }   /* ours live as long as the helper */

/* IHostApplication: the host's name; createInstance makes the IMessage and IAttributeList a component and its
   controller send each other */
typedef struct { void *vt; int refs; } v3host;
static v3res WINAPI64 h_query(void *t, const Steinberg_TUID iid, void **o) {
    if (v3same(iid, Steinberg_FUnknown_iid) || v3same(iid, Steinberg_Vst_IHostApplication_iid)) { *o = t; return V3OK; }
    *o = NULL; return Steinberg_kNoInterface;
}
static v3res WINAPI64 h_name(void *t, Steinberg_Vst_String128 n) { const char *s = "DAISY"; int i = 0; for (; s[i]; i++) n[i] = s[i]; n[i] = 0; return V3OK; }
static v3res WINAPI64 h_create(void *t, Steinberg_TUID cid, Steinberg_TUID iid, void **o);
static Steinberg_Vst_IHostApplicationVtbl V3HOSTVT = { h_query, v3_addref, v3_release_keep, h_name, h_create };
static v3host v3_hostapp = { &V3HOSTVT, 1 };

/* IAttributeList: integers, floats, strings and binary under string keys (a small list per message) */
typedef struct { char key[64]; int kind; int64_t i; double f; uint8_t *b; uint32_t n; } v3attr;
typedef struct { void *vt; int refs; v3attr a[32]; int na; } v3attrs;
static v3attr *at_find(v3attrs *l, const char *k, int make) {
    for (int i = 0; i < l->na; i++) if (!strcmp(l->a[i].key, k)) return &l->a[i];
    if (!make || l->na >= 32) return NULL;
    v3attr *a = &l->a[l->na++]; memset(a, 0, sizeof *a); snprintf(a->key, sizeof a->key, "%s", k); return a;
}
static v3res WINAPI64 at_query(void *t, const Steinberg_TUID iid, void **o) {
    if (v3same(iid, Steinberg_FUnknown_iid) || v3same(iid, Steinberg_Vst_IAttributeList_iid)) { *o = t; v3_addref(t); return V3OK; }
    *o = NULL; return Steinberg_kNoInterface;
}
static uint32_t WINAPI64 at_release(void *t) { v3attrs *l = t; int r = --l->refs; if (!r) { for (int i = 0; i < l->na; i++) free(l->a[i].b); free(l); } return r < 0 ? 0 : (uint32_t)r; }
static v3res WINAPI64 at_setint(void *t, Steinberg_Vst_IAttributeList_AttrID k, int64_t v) { v3attr *a = at_find(t, k, 1); if (!a) return Steinberg_kResultFalse; a->kind = 1; a->i = v; return V3OK; }
static v3res WINAPI64 at_getint(void *t, Steinberg_Vst_IAttributeList_AttrID k, int64_t *v) { v3attr *a = at_find(t, k, 0); if (!a || a->kind != 1) return Steinberg_kResultFalse; *v = a->i; return V3OK; }
static v3res WINAPI64 at_setfloat(void *t, Steinberg_Vst_IAttributeList_AttrID k, double v) { v3attr *a = at_find(t, k, 1); if (!a) return Steinberg_kResultFalse; a->kind = 2; a->f = v; return V3OK; }
static v3res WINAPI64 at_getfloat(void *t, Steinberg_Vst_IAttributeList_AttrID k, double *v) { v3attr *a = at_find(t, k, 0); if (!a || a->kind != 2) return Steinberg_kResultFalse; *v = a->f; return V3OK; }
static v3res WINAPI64 at_setbin(void *t, Steinberg_Vst_IAttributeList_AttrID k, const void *d, uint32_t n) {
    v3attr *a = at_find(t, k, 1); if (!a) return Steinberg_kResultFalse; free(a->b); a->b = malloc(n ? n : 1); memcpy(a->b, d, n); a->n = n; a->kind = 3; return V3OK;
}
static v3res WINAPI64 at_getbin(void *t, Steinberg_Vst_IAttributeList_AttrID k, const void **d, uint32_t *n) { v3attr *a = at_find(t, k, 0); if (!a || a->kind < 3) return Steinberg_kResultFalse; *d = a->b; *n = a->n; return V3OK; }
static v3res WINAPI64 at_setstr(void *t, Steinberg_Vst_IAttributeList_AttrID k, const Steinberg_Vst_TChar *s) {
    uint32_t n = 0; while (s[n]) n++; v3res r = at_setbin(t, k, s, 2 * (n + 1)); if (r == V3OK) at_find(t, k, 0)->kind = 4; return r;
}
static v3res WINAPI64 at_getstr(void *t, Steinberg_Vst_IAttributeList_AttrID k, Steinberg_Vst_TChar *s, uint32_t size) {
    v3attr *a = at_find(t, k, 0); if (!a || a->kind != 4 || !size) return Steinberg_kResultFalse;
    uint32_t n = a->n < size ? a->n : size; memcpy(s, a->b, n); s[size / 2 - 1] = 0; return V3OK;
}
static Steinberg_Vst_IAttributeListVtbl V3ATTRVT = { at_query, v3_addref, at_release, at_setint, at_getint, at_setfloat, at_getfloat, at_setstr, at_getstr, at_setbin, at_getbin };
static v3attrs *v3_attrs_new(void) { v3attrs *l = calloc(1, sizeof *l); l->vt = &V3ATTRVT; l->refs = 1; return l; }

/* IMessage: an id and its attributes */
typedef struct { void *vt; int refs; char id[128]; v3attrs *attrs; } v3msg;
static v3res WINAPI64 ms_query(void *t, const Steinberg_TUID iid, void **o) {
    if (v3same(iid, Steinberg_FUnknown_iid) || v3same(iid, Steinberg_Vst_IMessage_iid)) { *o = t; v3_addref(t); return V3OK; }
    *o = NULL; return Steinberg_kNoInterface;
}
static uint32_t WINAPI64 ms_release(void *t) { v3msg *m = t; int r = --m->refs; if (!r) { at_release(m->attrs); free(m); } return r < 0 ? 0 : (uint32_t)r; }
static Steinberg_FIDString WINAPI64 ms_getid(void *t) { return ((v3msg *)t)->id; }
static void WINAPI64 ms_setid(void *t, Steinberg_FIDString id) { snprintf(((v3msg *)t)->id, sizeof ((v3msg *)t)->id, "%s", id ? id : ""); }
static struct Steinberg_Vst_IAttributeList *WINAPI64 ms_attrs(void *t) { return (struct Steinberg_Vst_IAttributeList *)((v3msg *)t)->attrs; }
static Steinberg_Vst_IMessageVtbl V3MSGVT = { ms_query, v3_addref, ms_release, ms_getid, ms_setid, ms_attrs };
static v3res WINAPI64 h_create(void *t, Steinberg_TUID cid, Steinberg_TUID iid, void **o) {
    if (v3same(cid, Steinberg_Vst_IMessage_iid) && v3same(iid, Steinberg_Vst_IMessage_iid)) {
        v3msg *m = calloc(1, sizeof *m); m->vt = &V3MSGVT; m->refs = 1; m->attrs = v3_attrs_new(); *o = m; return V3OK;
    }
    if (v3same(cid, Steinberg_Vst_IAttributeList_iid) && v3same(iid, Steinberg_Vst_IAttributeList_iid)) { *o = v3_attrs_new(); return V3OK; }
    *o = NULL; return Steinberg_kResultFalse;
}

/* IBStream over a growing buffer (state in and out) */
typedef struct { void *vt; int refs; uint8_t *b; int64_t n, cap, pos; } v3stream;
static v3res WINAPI64 st_query(void *t, const Steinberg_TUID iid, void **o) {
    if (v3same(iid, Steinberg_FUnknown_iid) || v3same(iid, Steinberg_IBStream_iid)) { *o = t; v3_addref(t); return V3OK; }
    *o = NULL; return Steinberg_kNoInterface;
}
static v3res WINAPI64 st_read(void *t, void *buf, int32_t n, int32_t *got) {
    v3stream *s = t; int64_t k = s->n - s->pos; if (k > n) k = n; if (k < 0) k = 0;
    memcpy(buf, s->b + s->pos, (size_t)k); s->pos += k; if (got) *got = (int32_t)k; return V3OK;
}
static v3res WINAPI64 st_write(void *t, void *buf, int32_t n, int32_t *put) {
    v3stream *s = t; if (n < 0) return Steinberg_kInvalidArgument;
    if (s->pos + n > s->cap) { int64_t c = (s->pos + n) * 2 + 4096; uint8_t *b = realloc(s->b, (size_t)c); if (!b) return Steinberg_kOutOfMemory; s->b = b; s->cap = c; }
    memcpy(s->b + s->pos, buf, (size_t)n); s->pos += n; if (s->pos > s->n) s->n = s->pos; if (put) *put = n; return V3OK;
}
static v3res WINAPI64 st_seek(void *t, int64_t p, int32_t mode, int64_t *r) {
    v3stream *s = t; int64_t base = mode == 1 ? s->pos : mode == 2 ? s->n : 0, q = base + p;
    if (q < 0) q = 0; if (q > s->n) q = s->n; s->pos = q; if (r) *r = q; return V3OK;
}
static v3res WINAPI64 st_tell(void *t, int64_t *p) { if (p) *p = ((v3stream *)t)->pos; return V3OK; }
static Steinberg_IBStreamVtbl V3STREAMVT = { st_query, v3_addref, v3_release_keep, st_read, st_write, st_seek, st_tell };
static void v3_stream_init(v3stream *s) { memset(s, 0, sizeof *s); s->vt = &V3STREAMVT; s->refs = 1; }

/* IParameterChanges with one IParamValueQueue per changed parameter (the host's changes for the next block) */
typedef struct { void *vt; int refs; uint32_t id; int32_t off[16]; double v[16]; int n; } v3queue;
typedef struct { void *vt; int refs; v3queue q[256]; int n; } v3changes;
static v3res WINAPI64 q_query(void *t, const Steinberg_TUID iid, void **o) {
    if (v3same(iid, Steinberg_FUnknown_iid) || v3same(iid, Steinberg_Vst_IParamValueQueue_iid)) { *o = t; return V3OK; }
    *o = NULL; return Steinberg_kNoInterface;
}
static uint32_t WINAPI64 q_id(void *t) { return ((v3queue *)t)->id; }
static int32_t WINAPI64 q_count(void *t) { return ((v3queue *)t)->n; }
static v3res WINAPI64 q_get(void *t, int32_t i, int32_t *off, double *v) { v3queue *q = t; if (i < 0 || i >= q->n) return Steinberg_kInvalidArgument; *off = q->off[i]; *v = q->v[i]; return V3OK; }
static v3res WINAPI64 q_add(void *t, int32_t off, double v, int32_t *i) { v3queue *q = t; if (q->n >= 16) return Steinberg_kResultFalse; q->off[q->n] = off; q->v[q->n] = v; if (i) *i = q->n; q->n++; return V3OK; }
static Steinberg_Vst_IParamValueQueueVtbl V3QUEUEVT = { q_query, v3_addref, v3_release_keep, q_id, q_count, q_get, q_add };
static v3res WINAPI64 c_query(void *t, const Steinberg_TUID iid, void **o) {
    if (v3same(iid, Steinberg_FUnknown_iid) || v3same(iid, Steinberg_Vst_IParameterChanges_iid)) { *o = t; return V3OK; }
    *o = NULL; return Steinberg_kNoInterface;
}
static int32_t WINAPI64 c_count(void *t) { return ((v3changes *)t)->n; }
static struct Steinberg_Vst_IParamValueQueue *WINAPI64 c_data(void *t, int32_t i) { v3changes *c = t; return i >= 0 && i < c->n ? (struct Steinberg_Vst_IParamValueQueue *)&c->q[i] : NULL; }
static struct Steinberg_Vst_IParamValueQueue *WINAPI64 c_add(void *t, const uint32_t *id, int32_t *i) {
    v3changes *c = t;
    for (int k = 0; k < c->n; k++) if (c->q[k].id == *id) { if (i) *i = k; return (struct Steinberg_Vst_IParamValueQueue *)&c->q[k]; }
    if (c->n >= 256) return NULL;
    v3queue *q = &c->q[c->n]; memset(q, 0, sizeof *q); q->vt = &V3QUEUEVT; q->refs = 1; q->id = *id; if (i) *i = c->n; c->n++;
    return (struct Steinberg_Vst_IParamValueQueue *)q;
}
static Steinberg_Vst_IParameterChangesVtbl V3CHANGESVT = { c_query, v3_addref, v3_release_keep, c_count, c_data, c_add };

/* IEventList: the notes of the next block */
typedef struct { void *vt; int refs; struct Steinberg_Vst_Event e[512]; int n; } v3events;
static v3res WINAPI64 ev_query(void *t, const Steinberg_TUID iid, void **o) {
    if (v3same(iid, Steinberg_FUnknown_iid) || v3same(iid, Steinberg_Vst_IEventList_iid)) { *o = t; return V3OK; }
    *o = NULL; return Steinberg_kNoInterface;
}
static int32_t WINAPI64 ev_count(void *t) { return ((v3events *)t)->n; }
static v3res WINAPI64 ev_get(void *t, int32_t i, struct Steinberg_Vst_Event *e) { v3events *l = t; if (i < 0 || i >= l->n) return Steinberg_kInvalidArgument; *e = l->e[i]; return V3OK; }
static v3res WINAPI64 ev_add(void *t, struct Steinberg_Vst_Event *e) { v3events *l = t; if (l->n >= 512) return Steinberg_kResultFalse; l->e[l->n++] = *e; return V3OK; }
static Steinberg_Vst_IEventListVtbl V3EVENTSVT = { ev_query, v3_addref, v3_release_keep, ev_count, ev_get, ev_add };

/* ---------------------------------------------------------------- the hosted plug-in */
typedef struct {
    struct Steinberg_IPluginFactory *fac;
    struct Steinberg_Vst_IComponent *comp;
    struct Steinberg_Vst_IAudioProcessor *proc;
    struct Steinberg_Vst_IEditController *ctl;
    struct Steinberg_IPlugView *view;
    int separate, nin, nout, nparams, synth, has_editor, active, processing;
    uint32_t *ids;                          /* VST 2 index -> VST 3 parameter id */
    char name[64], vendor[64];
    double rate; int32_t block;
    v3changes changes; v3events events;
    uint8_t ae[160];                        /* the AEffect the shared helper code reads (64-bit layout) */
} v3plug;
static v3plug V3;

/* IComponentHandler: the plug-in's own edits (its editor), passed on as the helper's notes to the shim */
static v3res WINAPI64 ch_query(void *t, const Steinberg_TUID iid, void **o) {
    if (v3same(iid, Steinberg_FUnknown_iid) || v3same(iid, Steinberg_Vst_IComponentHandler_iid)) { *o = t; return V3OK; }
    *o = NULL; return Steinberg_kNoInterface;
}
static int v3_index(uint32_t id) { for (int i = 0; i < V3.nparams; i++) if (V3.ids[i] == id) return i; return -1; }
static v3res WINAPI64 ch_begin(void *t, uint32_t id) { int i = v3_index(id); if (i >= 0) ph_note(PN_BEGIN, i, 0, 0, 0); return V3OK; }
static v3res WINAPI64 ch_perform(void *t, uint32_t id, double v) {
    int i = v3_index(id); if (i < 0) return Steinberg_kInvalidArgument;
    uint32_t q = id; int32_t k; struct Steinberg_Vst_IParamValueQueue *pq = c_add(&V3.changes, &q, &k); if (pq) q_add(pq, 0, v, NULL);
    ph_note(PN_AUTOMATE, i, (float)v, 0, 0); return V3OK;
}
static v3res WINAPI64 ch_end(void *t, uint32_t id) { int i = v3_index(id); if (i >= 0) ph_note(PN_END, i, 0, 0, 0); return V3OK; }
static v3res WINAPI64 ch_restart(void *t, int32_t flags) { ph_note(PN_UPDATE, 0, 0, 0, 0); return V3OK; }
static Steinberg_Vst_IComponentHandlerVtbl V3HANDLERVT = { ch_query, v3_addref, v3_release_keep, ch_begin, ch_perform, ch_end, ch_restart };
static v3obj v3_handler = { &V3HANDLERVT, 1 };

/* IPlugFrame: the editor asks for a new size */
static v3res WINAPI64 fr_query(void *t, const Steinberg_TUID iid, void **o) {
    if (v3same(iid, Steinberg_FUnknown_iid) || v3same(iid, Steinberg_IPlugFrame_iid)) { *o = t; return V3OK; }
    *o = NULL; return Steinberg_kNoInterface;
}
static v3res WINAPI64 fr_resize(void *t, struct Steinberg_IPlugView *v, struct Steinberg_ViewRect *r) {
    int w = r->right - r->left, h = r->bottom - r->top;
    if (w > 0 && h > 0 && w <= PIPC_FBW && h <= PIPC_FBH && ph_sh) { ph_sh->ed_w = (uint32_t)w; ph_sh->ed_h = (uint32_t)h; ph_note(PN_SIZE, 0, 0, w, h); }
    if (v) v->lpVtbl->onSize(v, r);
    return V3OK;
}
static Steinberg_IPlugFrameVtbl V3FRAMEVT = { fr_query, v3_addref, v3_release_keep, fr_resize };
static v3obj v3_frame = { &V3FRAMEVT, 1 };

static void u8of16(const Steinberg_char16 *s, char *o, size_t n) { size_t i = 0; for (; s[i] && i + 1 < n; i++) o[i] = s[i] < 128 ? (char)s[i] : '?'; o[i] = 0; }
static int v3_bus_channels(Steinberg_Vst_BusDirection dir) {
    int32_t n = V3.comp->lpVtbl->getBusCount(V3.comp, Steinberg_Vst_MediaTypes_kAudio, dir);
    for (int32_t i = 0; i < n; i++) {
        struct Steinberg_Vst_BusInfo b; memset(&b, 0, sizeof b);
        if (V3.comp->lpVtbl->getBusInfo(V3.comp, Steinberg_Vst_MediaTypes_kAudio, dir, i, &b) == V3OK && b.busType == Steinberg_Vst_BusTypes_kMain) {
            V3.comp->lpVtbl->activateBus(V3.comp, Steinberg_Vst_MediaTypes_kAudio, dir, i, 1);
            return b.channelCount > PIPC_MAXCH ? PIPC_MAXCH : b.channelCount;
        }
    }
    return 0;
}
/* the controller's state follows the component's (a separate controller reads the component's settings from it) */
static void v3_sync_controller(void) {
    if (!V3.separate) return;
    v3stream s; v3_stream_init(&s);
    if (V3.comp->lpVtbl->getState(V3.comp, (struct Steinberg_IBStream *)&s) == V3OK) { s.pos = 0; V3.ctl->lpVtbl->setComponentState(V3.ctl, (struct Steinberg_IBStream *)&s); }
    free(s.b);
}
static void v3_setup(void) {
    if (!V3.proc) return;
    struct Steinberg_Vst_ProcessSetup ps = { Steinberg_Vst_ProcessModes_kRealtime, Steinberg_Vst_SymbolicSampleSizes_kSample32, V3.block, V3.rate };
    V3.proc->lpVtbl->setupProcessing(V3.proc, &ps);
}
static void v3_activate(int on) {
    if (on == V3.active) return;
    if (on) { v3_setup(); V3.comp->lpVtbl->setActive(V3.comp, 1); if (V3.proc) V3.proc->lpVtbl->setProcessing(V3.proc, 1); }
    else { if (V3.proc) V3.proc->lpVtbl->setProcessing(V3.proc, 0); V3.comp->lpVtbl->setActive(V3.comp, 0); }
    V3.active = on;
}

/* load: 0 and the AEffect the shared code reads, or -1 */
static uint64_t v3_load(void *getfactory, void *initdll) {
    if (initdll) ((WINAPI64 int (*)(void))initdll)();
    V3.fac = ((WINAPI64 struct Steinberg_IPluginFactory *(*)(void))getfactory)();
    if (!V3.fac) { fprintf(stderr, "vst3: GetPluginFactory gave nothing\n"); return 0; }
    struct Steinberg_PFactoryInfo fi; memset(&fi, 0, sizeof fi); V3.fac->lpVtbl->getFactoryInfo(V3.fac, &fi); snprintf(V3.vendor, sizeof V3.vendor, "%s", fi.vendor);
    /* the first audio effect class; its sub-categories (IPluginFactory2) say whether it is an instrument */
    struct Steinberg_IPluginFactory2 *f2 = NULL; V3.fac->lpVtbl->queryInterface(V3.fac, Steinberg_IPluginFactory2_iid, (void **)&f2);
    Steinberg_TUID cid; int found = 0;
    for (int32_t i = 0, n = V3.fac->lpVtbl->countClasses(V3.fac); i < n && !found; i++) {
        struct Steinberg_PClassInfo ci; memset(&ci, 0, sizeof ci);
        if (V3.fac->lpVtbl->getClassInfo(V3.fac, i, &ci) != V3OK || strcmp(ci.category, "Audio Module Class")) continue;
        memcpy(cid, ci.cid, 16); snprintf(V3.name, sizeof V3.name, "%s", ci.name); found = 1;
        if (f2) { struct Steinberg_PClassInfo2 c2; memset(&c2, 0, sizeof c2); if (f2->lpVtbl->getClassInfo2(f2, i, &c2) == V3OK && strstr(c2.subCategories, "Instrument")) V3.synth = 1; }
    }
    if (!found) { fprintf(stderr, "vst3: no audio effect class in the factory\n"); return 0; }
    if (V3.fac->lpVtbl->createInstance(V3.fac, cid, Steinberg_Vst_IComponent_iid, (void **)&V3.comp) != V3OK || !V3.comp) { fprintf(stderr, "vst3: the component was not made\n"); return 0; }
    if (V3.comp->lpVtbl->initialize(V3.comp, (struct Steinberg_FUnknown *)&v3_hostapp) != V3OK) { fprintf(stderr, "vst3: the component did not initialize\n"); return 0; }
    V3.comp->lpVtbl->queryInterface(V3.comp, Steinberg_Vst_IAudioProcessor_iid, (void **)&V3.proc);
    /* the controller: a class of its own (initialized and connected), or the component itself */
    Steinberg_TUID ccid;
    if (V3.comp->lpVtbl->getControllerClassId(V3.comp, ccid) == V3OK &&
        V3.fac->lpVtbl->createInstance(V3.fac, ccid, Steinberg_Vst_IEditController_iid, (void **)&V3.ctl) == V3OK && V3.ctl) {
        V3.separate = 1;
        V3.ctl->lpVtbl->initialize(V3.ctl, (struct Steinberg_FUnknown *)&v3_hostapp);
        struct Steinberg_Vst_IConnectionPoint *a = NULL, *b = NULL;
        V3.comp->lpVtbl->queryInterface(V3.comp, Steinberg_Vst_IConnectionPoint_iid, (void **)&a);
        V3.ctl->lpVtbl->queryInterface(V3.ctl, Steinberg_Vst_IConnectionPoint_iid, (void **)&b);
        if (a && b) { a->lpVtbl->connect(a, b); b->lpVtbl->connect(b, a); }
    } else V3.comp->lpVtbl->queryInterface(V3.comp, Steinberg_Vst_IEditController_iid, (void **)&V3.ctl);
    if (V3.ctl) { V3.ctl->lpVtbl->setComponentHandler(V3.ctl, (struct Steinberg_Vst_IComponentHandler *)&v3_handler); v3_sync_controller(); }
    V3.nin = v3_bus_channels(Steinberg_Vst_BusDirections_kInput); V3.nout = v3_bus_channels(Steinberg_Vst_BusDirections_kOutput);
    if (V3.comp->lpVtbl->getBusCount(V3.comp, Steinberg_Vst_MediaTypes_kEvent, Steinberg_Vst_BusDirections_kInput) > 0)
        V3.comp->lpVtbl->activateBus(V3.comp, Steinberg_Vst_MediaTypes_kEvent, Steinberg_Vst_BusDirections_kInput, 0, 1);
    if (V3.proc) {   /* the plug-in's own arrangements, as it reported them */
        Steinberg_Vst_SpeakerArrangement in = 0, out = 0;
        V3.proc->lpVtbl->getBusArrangement(V3.proc, Steinberg_Vst_BusDirections_kInput, 0, &in);
        V3.proc->lpVtbl->getBusArrangement(V3.proc, Steinberg_Vst_BusDirections_kOutput, 0, &out);
        V3.proc->lpVtbl->setBusArrangements(V3.proc, V3.nin ? &in : NULL, V3.nin ? 1 : 0, V3.nout ? &out : NULL, V3.nout ? 1 : 0);
    }
    /* parameters, by index, skipping the read-only ones a host cannot set (meters) */
    int32_t np = V3.ctl ? V3.ctl->lpVtbl->getParameterCount(V3.ctl) : 0;
    V3.ids = calloc(np > 0 ? np : 1, sizeof *V3.ids);
    for (int32_t i = 0; i < np; i++) {
        struct Steinberg_Vst_ParameterInfo pi; memset(&pi, 0, sizeof pi);
        if (V3.ctl->lpVtbl->getParameterInfo(V3.ctl, i, &pi) != V3OK || (pi.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly)) continue;
        V3.ids[V3.nparams++] = pi.id;
    }
    if (V3.ctl) { struct Steinberg_IPlugView *v = V3.ctl->lpVtbl->createView(V3.ctl, "editor"); if (v) { V3.has_editor = 1; v->lpVtbl->release(v); } }
    V3.changes.vt = &V3CHANGESVT; V3.events.vt = &V3EVENTSVT; V3.rate = 44100; V3.block = 512;
    /* the AEffect the shared code reads (64-bit layout, plughost.h ph_off64): counts, flags, id */
    int32_t *f32 = (int32_t *)V3.ae; f32[0] = 0x56737450;                         /* kEffectMagic 'VstP' */
    *(int32_t *)(V3.ae + 40) = 1; *(int32_t *)(V3.ae + 44) = V3.nparams; *(int32_t *)(V3.ae + 48) = V3.nin; *(int32_t *)(V3.ae + 52) = V3.nout;
    *(int32_t *)(V3.ae + 56) = (V3.has_editor ? 1 : 0) | (1 << 4) | (1 << 5) | (V3.synth ? 1 << 8 : 0);   /* editor, replacing, chunks, synth */
    /* the VST 2 style id: four letters from the class id (an Audio Unit's subtype must be printable) */
    uint32_t h = 2166136261u; for (int i = 0; i < 16; i++) h = (h ^ (uint8_t)cid[i]) * 16777619u;
    static const char L[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"; uint8_t id4[4];
    for (int i = 0; i < 4; i++) { id4[i] = (uint8_t)L[h % 52]; h /= 52; }
    *(int32_t *)(V3.ae + 112) = (int32_t)((uint32_t)id4[0] << 24 | (uint32_t)id4[1] << 16 | (uint32_t)id4[2] << 8 | id4[3]); *(int32_t *)(V3.ae + 116) = 1;
    if (v3log()) fprintf(stderr, "vst3: '%s' by '%s': %d params, %d in, %d out, %s controller%s%s\n", V3.name, V3.vendor, V3.nparams, V3.nin, V3.nout,
                         V3.separate ? "separate" : "single", V3.has_editor ? ", editor" : "", V3.synth ? ", instrument" : "");
    return (uint64_t)(uintptr_t)V3.ae;
}

/* ---------------------------------------------------------------- the helper's VST 2 shaped calls */
static double v3_get(int32_t i) { return V3.ctl && i >= 0 && i < V3.nparams ? V3.ctl->lpVtbl->getParamNormalized(V3.ctl, V3.ids[i]) : 0; }
static void v3_set(int32_t i, float v) {
    if (!V3.ctl || i < 0 || i >= V3.nparams) return;
    V3.ctl->lpVtbl->setParamNormalized(V3.ctl, V3.ids[i], v);
    uint32_t id = V3.ids[i]; int32_t k; struct Steinberg_Vst_IParamValueQueue *q = c_add(&V3.changes, &id, &k); if (q) q_add(q, 0, v, NULL);
}
static void v3_str(int32_t i, char *out, int which) {   /* 0 name, 1 unit, 2 the value as the plug-in writes it */
    out[0] = 0; if (!V3.ctl || i < 0 || i >= V3.nparams) return;
    if (which == 2) { Steinberg_Vst_String128 s; memset(s, 0, sizeof s); if (V3.ctl->lpVtbl->getParamStringByValue(V3.ctl, V3.ids[i], v3_get(i), s) == V3OK) u8of16(s, out, 64); return; }
    for (int32_t k = 0, n = V3.ctl->lpVtbl->getParameterCount(V3.ctl); k < n; k++) {
        struct Steinberg_Vst_ParameterInfo pi; memset(&pi, 0, sizeof pi);
        if (V3.ctl->lpVtbl->getParameterInfo(V3.ctl, k, &pi) == V3OK && pi.id == V3.ids[i]) { u8of16(which ? pi.units : pi.title, out, 64); return; }
    }
}
/* state: "DV3S", the component's length and stream, the controller's length and stream */
static int64_t v3_getchunk(uint8_t *out, int64_t cap) {
    v3stream a, b; v3_stream_init(&a); v3_stream_init(&b);
    V3.comp->lpVtbl->getState(V3.comp, (struct Steinberg_IBStream *)&a);
    if (V3.separate && V3.ctl) V3.ctl->lpVtbl->getState(V3.ctl, (struct Steinberg_IBStream *)&b);
    int64_t n = 4 + 8 + a.n + 8 + b.n;
    if (n <= cap) { memcpy(out, "DV3S", 4); memcpy(out + 4, &a.n, 8); memcpy(out + 12, a.b, (size_t)a.n); memcpy(out + 12 + a.n, &b.n, 8); memcpy(out + 20 + a.n, b.b, (size_t)b.n); }
    free(a.b); free(b.b); return n <= cap ? n : 0;
}
static void v3_setchunk(const uint8_t *in, int64_t n) {
    if (n < 20 || memcmp(in, "DV3S", 4)) return;
    int64_t an, bn; memcpy(&an, in + 4, 8); if (an < 0 || 20 + an > n) return; memcpy(&bn, in + 12 + an, 8); if (bn < 0 || 20 + an + bn > n) return;
    v3stream a, b; v3_stream_init(&a); v3_stream_init(&b);
    a.b = (uint8_t *)in + 12; a.n = a.cap = an; b.b = (uint8_t *)in + 20 + an; b.n = b.cap = bn;
    V3.comp->lpVtbl->setState(V3.comp, (struct Steinberg_IBStream *)&a);
    if (V3.separate && V3.ctl) { a.pos = 0; V3.ctl->lpVtbl->setComponentState(V3.ctl, (struct Steinberg_IBStream *)&a); if (bn) V3.ctl->lpVtbl->setState(V3.ctl, (struct Steinberg_IBStream *)&b); }
}
/* VST 2 MIDI events (32 bytes each, plughost's chunk area) into the next block's note events */
static void v3_events(const uint8_t *ev, int n) {
    for (int i = 0; i < n; i++) {
        const uint8_t *p = ev + 32 * i; int32_t type, delta; memcpy(&type, p, 4); memcpy(&delta, p + 8, 4); if (type != 1) continue;
        uint8_t st = p[24] & 0xf0, ch = p[24] & 15, d1 = p[25] & 127, d2 = p[26] & 127;
        struct Steinberg_Vst_Event e; memset(&e, 0, sizeof e); e.sampleOffset = delta; e.busIndex = 0;
        if (st == 0x90 && d2) { e.type = Steinberg_Vst_Event_EventTypes_kNoteOnEvent; e.Steinberg_Vst_Event_noteOn.channel = ch; e.Steinberg_Vst_Event_noteOn.pitch = d1; e.Steinberg_Vst_Event_noteOn.velocity = d2 / 127.f; e.Steinberg_Vst_Event_noteOn.noteId = -1; }
        else if (st == 0x80 || st == 0x90) { e.type = Steinberg_Vst_Event_EventTypes_kNoteOffEvent; e.Steinberg_Vst_Event_noteOff.channel = ch; e.Steinberg_Vst_Event_noteOff.pitch = d1; e.Steinberg_Vst_Event_noteOff.velocity = d2 / 127.f; e.Steinberg_Vst_Event_noteOff.noteId = -1; }
        else if (st == 0xA0) { e.type = Steinberg_Vst_Event_EventTypes_kPolyPressureEvent; e.Steinberg_Vst_Event_polyPressure.channel = ch; e.Steinberg_Vst_Event_polyPressure.pitch = d1; e.Steinberg_Vst_Event_polyPressure.pressure = d2 / 127.f; e.Steinberg_Vst_Event_polyPressure.noteId = -1; }
        else continue;
        ev_add(&V3.events, &e);
    }
}
static void v3_block(float **in, float **out, int32_t n);
static void v3_process(float **in, float **out, int32_t n) {
    if (!V3.proc) return;
    if (!V3.active) v3_activate(1);
    /* never more than the block size the plug-in was set up for (a bigger block may be refused, giving silence) */
    for (int32_t done = 0; done < n;) {
        int32_t k = n - done > V3.block ? V3.block : n - done;
        float *ip[PIPC_MAXCH], *op[PIPC_MAXCH];
        for (int c = 0; c < V3.nin; c++) ip[c] = in[c] + done;
        for (int c = 0; c < V3.nout; c++) op[c] = out[c] + done;
        v3_block(ip, op, k); done += k;
    }
}
static void v3_block(float **in, float **out, int32_t n) {
    struct Steinberg_Vst_AudioBusBuffers bi, bo; memset(&bi, 0, sizeof bi); memset(&bo, 0, sizeof bo);
    bi.numChannels = V3.nin; bi.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = in;
    bo.numChannels = V3.nout; bo.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = out;
    struct Steinberg_Vst_ProcessContext pc; memset(&pc, 0, sizeof pc); pc.sampleRate = V3.rate;
    if (ph_sh && ph_sh->time.valid) {
        const pipc_time *t = &ph_sh->time;
        pc.state = (uint32_t)(t->flags & 0x3e0e); pc.projectTimeSamples = (int64_t)t->samplePos; pc.projectTimeMusic = t->ppqPos; pc.tempo = t->tempo;
        pc.barPositionMusic = t->barStartPos; pc.cycleStartMusic = t->cycleStart; pc.cycleEndMusic = t->cycleEnd; pc.timeSigNumerator = t->num; pc.timeSigDenominator = t->den;
    }
    struct Steinberg_Vst_ProcessData d; memset(&d, 0, sizeof d);
    d.processMode = Steinberg_Vst_ProcessModes_kRealtime; d.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32; d.numSamples = n;
    d.numInputs = V3.nin ? 1 : 0; d.numOutputs = V3.nout ? 1 : 0; d.inputs = &bi; d.outputs = &bo;
    d.inputParameterChanges = (struct Steinberg_Vst_IParameterChanges *)&V3.changes; d.inputEvents = (struct Steinberg_Vst_IEventList *)&V3.events; d.processContext = &pc;
    v3res r = V3.proc->lpVtbl->process(V3.proc, &d);
    if (v3log()) {   /* the first blocks: what went in and came out */
        static int shown; if (shown++ < 3) { float pi = 0, po = 0; for (int32_t i = 0; i < n; i++) { if (V3.nin && fabsf(in[0][i]) > pi) pi = fabsf(in[0][i]); if (V3.nout && fabsf(out[0][i]) > po) po = fabsf(out[0][i]); }
            fprintf(stderr, "vst3: process %d frames -> %d, in peak %.3f, out peak %.3f, active %d\n", (int)n, (int)r, pi, po, V3.active); }
    }
    V3.changes.n = 0; V3.events.n = 0;
}
/* the editor: an "HWND" view in the window the helper made for it */
static int v3_editor_open(uint64_t parent, int *w, int *h) {
    if (!V3.ctl) return 0;
    if (!V3.view) V3.view = V3.ctl->lpVtbl->createView(V3.ctl, "editor");
    if (!V3.view || V3.view->lpVtbl->isPlatformTypeSupported(V3.view, "HWND") != V3OK) return 0;
    V3.view->lpVtbl->setFrame(V3.view, (struct Steinberg_IPlugFrame *)&v3_frame);
    struct Steinberg_ViewRect r = {0, 0, 0, 0}; V3.view->lpVtbl->getSize(V3.view, &r);
    *w = r.right - r.left; *h = r.bottom - r.top;
    return V3.view->lpVtbl->attached(V3.view, (void *)(uintptr_t)parent, "HWND") == V3OK;
}
static void v3_editor_close(void) { if (V3.view) { V3.view->lpVtbl->removed(V3.view); V3.view->lpVtbl->release(V3.view); V3.view = NULL; } }
static int v3_editor_rect(int *w, int *h) {
    struct Steinberg_IPlugView *v = V3.view ? V3.view : V3.ctl ? V3.ctl->lpVtbl->createView(V3.ctl, "editor") : NULL; if (!v) return 0;
    struct Steinberg_ViewRect r = {0, 0, 0, 0}; v->lpVtbl->getSize(v, &r); *w = r.right - r.left; *h = r.bottom - r.top;
    if (v != V3.view) v->lpVtbl->release(v);
    return *w > 0 && *h > 0;
}
