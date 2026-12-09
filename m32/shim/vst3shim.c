/* The VST 3 plug-in a host loads for a converted plug-in, beside the VST 2 one (vstshim.c) and the Audio Unit
   (aushim.c). Like them it has no audio code of its own: it starts the helper (the rewritten plug-in,
   plugclient.h) and speaks the helper's protocol, which carries VST 2's model (indexed parameters 0..1, MIDI events,
   a program chunk, the plug-in's editor drawn by the helper and shown by editview.m).

   One class, a single component: the object is the component, the audio processor and the edit controller at once
   (hosts ask the component for IEditController when getControllerClassId answers false). Parameter ids are the
   VST 2 indexes; values are already normalized. Written against Steinberg's VST 3 C API (vst3_c_api.h, BSD-style
   licence beside it).
   Build (convert.sh): clang -bundle -arch x86_64 -arch arm64 -DV3_NAME=... -DV3_VENDOR=... -DV3_CID=... -DV3_SUB=...
   vst3shim.c editview.m -framework Cocoa -framework CoreFoundation -o <Name>.vst3/Contents/MacOS/<Name> */
#include "vst3_c_api.h"
#include "plugclient.h"
#include "editview.h"
#include <CoreFoundation/CoreFoundation.h>

#ifndef V3_NAME
#define V3_NAME "Converted plug-in"
#endif
#ifndef V3_VENDOR
#define V3_VENDOR "DAISY"
#endif
#ifndef V3_CID              /* 32 hex digits: the class id (convert.sh derives it from the plug-in's name and id) */
#define V3_CID "44415359000000000000000000000001"
#endif
#ifndef V3_SUB
#define V3_SUB "Fx"
#endif
#define OK Steinberg_kResultOk
#define FALSE_ Steinberg_kResultFalse
#define NOIF Steinberg_kNoInterface
#define API SMTG_STDMETHODCALLTYPE

typedef Steinberg_tresult tres;
static int same(const void *a, const void *b) { return memcmp(a, b, 16) == 0; }
static void cid_bytes(Steinberg_TUID out) {
    for (int i = 0; i < 16; i++) { unsigned v = 0; sscanf(&V3_CID[2 * i], "%2x", &v); out[i] = (char)v; }
}
static void u16(Steinberg_Vst_String128 o, const char *s) {   /* ASCII/UTF-8 into the UTF-16 string VST 3 uses */
    int i = 0; for (; s && s[i] && i < 127; i++) o[i] = (Steinberg_char16)(unsigned char)s[i]; o[i] = 0;
}

/* ---------------------------------------------------------------- the plug-in object */
enum { effMainsChanged = 12, effSetSampleRate = 10, effSetBlockSize = 11, effFlagsHasEditor = 1, effFlagsProgramChunks = 1 << 5,
       effFlagsIsSynth = 1 << 8, effEditGetRect = 13, effEditOpen = 14, effEditClose = 15, effClose = 1 };
typedef struct obj obj;
typedef struct { Steinberg_IPlugViewVtbl *vt; obj *o; int refs; void *view; struct Steinberg_IPlugFrame *frame; int w, h; } view3;
struct obj {
    Steinberg_Vst_IComponentVtbl *comp;          /* each interface pointer is the address of one of these fields */
    Steinberg_Vst_IAudioProcessorVtbl *proc;
    Steinberg_Vst_IEditControllerVtbl *ctl;
    Steinberg_Vst_IProcessContextRequirementsVtbl *req;
    int refs, started, active;
    pclient c; pipc_info in;
    struct Steinberg_Vst_IComponentHandler *handler;
    view3 *view;
    double *pv;                                  /* the parameters' values as the host last saw them */
    double *def;                                 /* each parameter's value when the plug-in opened: its default */
};
#define FROM(p, field) ((obj *)((char *)(p) - offsetof(obj, field)))

static int32_t dispatch(obj *o, int op, int index, int64_t value, float opt, pipc_msg *out) {
    pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_DISPATCH; m.opcode = op; m.index = index; m.value = value; m.opt = opt;
    if (pc_call(&o->c, &m)) return 0;
    if (out) *out = m;
    return (int32_t)m.ret;
}
static void setparam(obj *o, int i, float v) { pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_SETPARAM; m.index = i; m.fval = v; pc_call(&o->c, &m); }
static float getparam(obj *o, int i) { pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_GETPARAM; m.index = i; return pc_call(&o->c, &m) ? 0 : m.fval; }
static void pstring(obj *o, int op, int i, char *buf, size_t n) {
    pipc_msg m; buf[0] = 0;
    if (dispatch(o, op, i, 0, 0, &m) >= 0) { m.data[PIPC_DATA - 1] = 0; snprintf(buf, n, "%s", (char *)m.data); }
}
static int start(obj *o) {                      /* the helper, once, when the host initializes the component */
    if (o->started) return o->c.dead ? -1 : 0;
    o->started = 1;
    if (pc_start(&o->c, (const void *)start)) return -1;
    pipc_msg m; memset(&m, 0, sizeof m); m.op = PIPC_INFO;
    if (pc_call(&o->c, &m) || m.op != PIPC_INFO) { pc_stop(&o->c); return -1; }
    memcpy(&o->in, m.data, sizeof o->in);
    if (o->in.numInputs > PIPC_MAXCH) o->in.numInputs = PIPC_MAXCH;
    if (o->in.numOutputs > PIPC_MAXCH) o->in.numOutputs = PIPC_MAXCH;
    o->pv = calloc(o->in.numParams > 0 ? o->in.numParams : 1, sizeof *o->pv); o->def = calloc(o->in.numParams > 0 ? o->in.numParams : 1, sizeof *o->def);
    for (int i = 0; i < o->in.numParams; i++) o->def[i] = o->pv[i] = getparam(o, i);
    return 0;
}
static uint32_t addref(obj *o) { return (uint32_t)++o->refs; }
static uint32_t release(obj *o) {
    int r = --o->refs;
    if (r == 0) {
        if (o->started && !o->c.dead) dispatch(o, effClose, 0, 0, 0, NULL);
        pc_stop(&o->c); if (o->handler) o->handler->lpVtbl->release(o->handler); free(o->pv); free(o->def); free(o);
    }
    return (uint32_t)(r < 0 ? 0 : r);
}
static tres query(obj *o, const Steinberg_TUID iid, void **out) {
    if (same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPluginBase_iid) || same(iid, Steinberg_Vst_IComponent_iid)) *out = &o->comp;
    else if (same(iid, Steinberg_Vst_IAudioProcessor_iid)) *out = &o->proc;
    else if (same(iid, Steinberg_Vst_IEditController_iid)) *out = &o->ctl;
    else if (same(iid, Steinberg_Vst_IProcessContextRequirements_iid)) *out = &o->req;
    else { *out = NULL; return NOIF; }
    addref(o); return OK;
}

/* ---------------------------------------------------------------- IComponent */
static tres API c_query(void *t, const Steinberg_TUID iid, void **out) { return query(FROM(t, comp), iid, out); }
static uint32_t API c_addref(void *t) { return addref(FROM(t, comp)); }
static uint32_t API c_release(void *t) { return release(FROM(t, comp)); }
static tres API c_initialize(void *t, struct Steinberg_FUnknown *ctx) { return start(FROM(t, comp)) ? Steinberg_kResultFalse : OK; }
static tres API c_terminate(void *t) { return OK; }
static tres API c_controller(void *t, Steinberg_TUID cid) { return FALSE_; }   /* a single component */
static tres API c_iomode(void *t, Steinberg_Vst_IoMode m) { return OK; }
static int32_t API c_buscount(void *t, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir) {
    obj *o = FROM(t, comp);
    if (type == Steinberg_Vst_MediaTypes_kAudio) return dir == Steinberg_Vst_BusDirections_kInput ? (o->in.numInputs > 0) : (o->in.numOutputs > 0);
    return dir == Steinberg_Vst_BusDirections_kInput ? 1 : 0;   /* MIDI in: notes for an instrument, controllers for any */
}
static tres API c_businfo(void *t, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir, int32_t index, struct Steinberg_Vst_BusInfo *b) {
    obj *o = FROM(t, comp);
    if (index != 0 || c_buscount(t, type, dir) < 1) return Steinberg_kInvalidArgument;
    memset(b, 0, sizeof *b); b->mediaType = type; b->direction = dir; b->busType = Steinberg_Vst_BusTypes_kMain;
    b->flags = Steinberg_Vst_BusInfo_BusFlags_kDefaultActive;
    if (type == Steinberg_Vst_MediaTypes_kAudio) { b->channelCount = dir == Steinberg_Vst_BusDirections_kInput ? o->in.numInputs : o->in.numOutputs; u16(b->name, dir == Steinberg_Vst_BusDirections_kInput ? "Input" : "Output"); }
    else { b->channelCount = 16; u16(b->name, "MIDI In"); }
    return OK;
}
static tres API c_routing(void *t, struct Steinberg_Vst_RoutingInfo *a, struct Steinberg_Vst_RoutingInfo *b) { return FALSE_; }
static tres API c_activatebus(void *t, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir, int32_t i, Steinberg_TBool st) { return OK; }
static tres API c_setactive(void *t, Steinberg_TBool st) {
    obj *o = FROM(t, comp); o->active = st != 0; dispatch(o, effMainsChanged, 0, st ? 1 : 0, 0, NULL); return OK;
}
/* the state: "DSY3", a kind (1: the plug-in's own chunk, 2: the parameters as floats), a length, the bytes */
static int sread(struct Steinberg_IBStream *s, void *b, int32_t n) { int32_t got = 0; return s->lpVtbl->read(s, b, n, &got) == OK && got == n ? 0 : -1; }
static int swrite(struct Steinberg_IBStream *s, const void *b, int32_t n) { int32_t put = 0; return s->lpVtbl->write(s, (void *)b, n, &put) == OK && put == n ? 0 : -1; }
static tres API c_getstate(void *t, struct Steinberg_IBStream *s) {
    obj *o = FROM(t, comp); if (!s || !o->c.sh) return Steinberg_kInvalidArgument;
    int32_t kind = 2, len; const void *data; float *pf = NULL; pipc_msg m;
    if (o->in.flags & effFlagsProgramChunks) {
        memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_DISPATCH; m.opcode = PV_GETCHUNK; m.index = 0;
        if (!pc_call(&o->c, &m) && m.len > 0) { kind = 1; len = m.len; data = o->c.sh->chunk; goto write; }
    }
    pf = calloc(o->in.numParams > 0 ? o->in.numParams : 1, sizeof *pf);
    for (int i = 0; i < o->in.numParams; i++) pf[i] = getparam(o, i);
    len = 4 * o->in.numParams; data = pf;
write:;
    int r = swrite(s, "DSY3", 4) || swrite(s, &kind, 4) || swrite(s, &len, 4) || (len && swrite(s, data, len));
    free(pf); return r ? Steinberg_kResultFalse : OK;
}
static tres API c_setstate(void *t, struct Steinberg_IBStream *s) {
    obj *o = FROM(t, comp); if (!s || !o->c.sh) return Steinberg_kInvalidArgument;
    char mg[4]; int32_t kind, len;
    if (sread(s, mg, 4) || memcmp(mg, "DSY3", 4) || sread(s, &kind, 4) || sread(s, &len, 4) || len < 0 || len > (int32_t)PIPC_CHUNK) return Steinberg_kResultFalse;
    uint8_t *b = malloc(len ? len : 1); if (len && sread(s, b, len)) { free(b); return Steinberg_kResultFalse; }
    if (kind == 1) {
        memcpy(o->c.sh->chunk, b, len);
        pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_DISPATCH; m.opcode = PV_SETCHUNK; m.index = 0; m.value = len; m.len = len; pc_call(&o->c, &m);
    } else for (int i = 0; i < len / 4 && i < o->in.numParams; i++) setparam(o, i, ((float *)b)[i]);
    for (int i = 0; i < o->in.numParams; i++) o->pv[i] = getparam(o, i);
    if (o->handler) o->handler->lpVtbl->restartComponent(o->handler, Steinberg_Vst_RestartFlags_kParamValuesChanged);   /* the host rereads them */
    free(b); return OK;
}
static Steinberg_Vst_IComponentVtbl COMP = { c_query, c_addref, c_release, c_initialize, c_terminate, c_controller, c_iomode,
    c_buscount, c_businfo, c_routing, c_activatebus, c_setactive, c_setstate, c_getstate };

/* ---------------------------------------------------------------- IAudioProcessor */
static tres API p_query(void *t, const Steinberg_TUID iid, void **out) { return query(FROM(t, proc), iid, out); }
static uint32_t API p_addref(void *t) { return addref(FROM(t, proc)); }
static uint32_t API p_release(void *t) { return release(FROM(t, proc)); }
static Steinberg_Vst_SpeakerArrangement arr(int n) { return n == 1 ? (Steinberg_Vst_SpeakerArrangement)(1 << 19) : n >= 64 ? ~0ull : ((1ull << n) - 1); }
static int bits(Steinberg_Vst_SpeakerArrangement a) { int n = 0; while (a) { n += a & 1; a >>= 1; } return n; }
static tres API p_setarr(void *t, Steinberg_Vst_SpeakerArrangement *ins, int32_t ni, Steinberg_Vst_SpeakerArrangement *outs, int32_t no) {
    obj *o = FROM(t, proc);   /* the plug-in's own channel counts only: anything else is refused and the host keeps ours */
    if (ni != (o->in.numInputs > 0) || no != (o->in.numOutputs > 0)) return FALSE_;
    if (ni && bits(ins[0]) != o->in.numInputs) return FALSE_;
    if (no && bits(outs[0]) != o->in.numOutputs) return FALSE_;
    return OK;
}
static tres API p_getarr(void *t, Steinberg_Vst_BusDirection dir, int32_t i, Steinberg_Vst_SpeakerArrangement *a) {
    obj *o = FROM(t, proc); int n = dir == Steinberg_Vst_BusDirections_kInput ? o->in.numInputs : o->in.numOutputs;
    if (i != 0 || n <= 0) return Steinberg_kInvalidArgument; *a = arr(n); return OK;
}
static tres API p_cansize(void *t, int32_t s) { return s == Steinberg_Vst_SymbolicSampleSizes_kSample32 ? OK : FALSE_; }
static uint32_t API p_latency(void *t) { return (uint32_t)FROM(t, proc)->in.initialDelay; }
static tres API p_setup(void *t, struct Steinberg_Vst_ProcessSetup *s) {
    obj *o = FROM(t, proc);
    dispatch(o, effSetSampleRate, 0, 0, (float)s->sampleRate, NULL);
    dispatch(o, effSetBlockSize, 0, s->maxSamplesPerBlock, 0, NULL);
    return OK;
}
static tres API p_setprocessing(void *t, Steinberg_TBool st) { return OK; }
static void transport(obj *o, const struct Steinberg_Vst_ProcessContext *x) {
    pipc_time tm; memset(&tm, 0, sizeof tm);
    if (x) {   /* VST 3's state bits for playing, cycle, recording and the valid fields sit where VST 2's do */
        tm.sampleRate = x->sampleRate; tm.samplePos = (double)x->projectTimeSamples; tm.ppqPos = x->projectTimeMusic; tm.tempo = x->tempo;
        tm.barStartPos = x->barPositionMusic; tm.cycleStart = x->cycleStartMusic; tm.cycleEnd = x->cycleEndMusic;
        tm.num = x->timeSigNumerator; tm.den = x->timeSigDenominator; tm.flags = (int32_t)(x->state & 0x3e0e); tm.valid = 1;
    }
    o->c.sh->time = tm;
}
typedef struct { int32_t type, byteSize, deltaFrames, flags, noteLength, noteOffset; uint8_t midi[4]; int8_t detune; uint8_t offVel, r1, r2; } vstmidi;
static tres API p_process(void *t, struct Steinberg_Vst_ProcessData *d) {
    obj *o = FROM(t, proc); pipc_shm *sh = o->c.sh; if (!sh) return Steinberg_kResultFalse;
    /* parameter changes: the last value of each queue, before the block */
    struct Steinberg_Vst_IParameterChanges *pc = d->inputParameterChanges;
    if (pc) for (int32_t q = 0, nq = pc->lpVtbl->getParameterCount(pc); q < nq; q++) {
        struct Steinberg_Vst_IParamValueQueue *pq = pc->lpVtbl->getParameterData(pc, q); if (!pq) continue;
        int32_t np = pq->lpVtbl->getPointCount(pq), off; double v; uint32_t id = pq->lpVtbl->getParameterId(pq);
        if (np > 0 && pq->lpVtbl->getPoint(pq, np - 1, &off, &v) == OK && (int32_t)id < o->in.numParams) { setparam(o, (int)id, (float)v); o->pv[id] = v; }
    }
    /* notes and controllers: VST 2 MIDI events at their sample offsets */
    struct Steinberg_Vst_IEventList *el = d->inputEvents;
    if (el) {
        int32_t n = el->lpVtbl->getEventCount(el), k = 0;
        for (int32_t i = 0; i < n && k < (int32_t)(PIPC_EVENTS / 32); i++) {
            struct Steinberg_Vst_Event e; if (el->lpVtbl->getEvent(el, i, &e) != OK) continue;
            vstmidi v; memset(&v, 0, sizeof v); v.type = 1; v.byteSize = 32; v.deltaFrames = e.sampleOffset; v.flags = 1;   /* realtime */
            if (e.type == Steinberg_Vst_Event_EventTypes_kNoteOnEvent) {
                const struct Steinberg_Vst_NoteOnEvent *x = &e.Steinberg_Vst_Event_noteOn;
                v.midi[0] = 0x90 | (x->channel & 15); v.midi[1] = x->pitch & 127; v.midi[2] = (uint8_t)(x->velocity * 127 + 0.5f) ?: 1;
            } else if (e.type == Steinberg_Vst_Event_EventTypes_kNoteOffEvent) {
                const struct Steinberg_Vst_NoteOffEvent *x = &e.Steinberg_Vst_Event_noteOff;
                v.midi[0] = 0x80 | (x->channel & 15); v.midi[1] = x->pitch & 127; v.midi[2] = (uint8_t)(x->velocity * 127 + 0.5f);
            } else if (e.type == Steinberg_Vst_Event_EventTypes_kPolyPressureEvent) {
                const struct Steinberg_Vst_PolyPressureEvent *x = &e.Steinberg_Vst_Event_polyPressure;
                v.midi[0] = 0xA0 | (x->channel & 15); v.midi[1] = x->pitch & 127; v.midi[2] = (uint8_t)(x->pressure * 127 + 0.5f);
            } else continue;
            memcpy(sh->events + 32 * k++, &v, 32);
        }
        if (k) { pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_DISPATCH; m.opcode = PV_PROCESSEVENTS; m.len = 32 * k; pc_call(&o->c, &m); }
    }
    if (d->numSamples <= 0) return OK;           /* a flush of parameters only */
    transport(o, d->processContext);
    float **in = d->numInputs > 0 ? d->inputs[0].Steinberg_Vst_AudioBusBuffers_channelBuffers32 : NULL;
    float **out = d->numOutputs > 0 ? d->outputs[0].Steinberg_Vst_AudioBusBuffers_channelBuffers32 : NULL;
    int ni = d->numInputs > 0 ? d->inputs[0].numChannels : 0, no = d->numOutputs > 0 ? d->outputs[0].numChannels : 0;
    for (int32_t done = 0; done < d->numSamples;) {
        int32_t n = d->numSamples - done > PIPC_MAXFRAMES ? PIPC_MAXFRAMES : d->numSamples - done;
        for (int c = 0; c < o->in.numInputs; c++) { if (in && c < ni) memcpy(sh->in[c], in[c] + done, 4 * (size_t)n); else memset(sh->in[c], 0, 4 * (size_t)n); }
        pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_PROCESS; m.value = n;
        int ok = !pc_call(&o->c, &m);
        for (int c = 0; out && c < no; c++)
            for (int32_t i = 0; i < n; i++) out[c][done + i] = ok && c < o->in.numOutputs ? sh->out[c][i] : 0;
        done += n;
    }
    if (d->numOutputs > 0) d->outputs[0].silenceFlags = 0;
    return OK;
}
static uint32_t API p_tail(void *t) { return 0; }
static Steinberg_Vst_IAudioProcessorVtbl PROC = { p_query, p_addref, p_release, p_setarr, p_getarr, p_cansize, p_latency,
    p_setup, p_setprocessing, p_process, p_tail };

/* ---------------------------------------------------------------- IProcessContextRequirements (VST 3.7: mandatory) */
/* what VST 2's transport carries, which the helper hands the plug-in (pipc_time) */
static tres API r_query(void *t, const Steinberg_TUID iid, void **out) { return query(FROM(t, req), iid, out); }
static uint32_t API r_addref(void *t) { return addref(FROM(t, req)); }
static uint32_t API r_release(void *t) { return release(FROM(t, req)); }
static uint32_t API r_needs(void *t) {
    return Steinberg_Vst_IProcessContextRequirements_Flags_kNeedProjectTimeMusic | Steinberg_Vst_IProcessContextRequirements_Flags_kNeedBarPositionMusic
         | Steinberg_Vst_IProcessContextRequirements_Flags_kNeedCycleMusic | Steinberg_Vst_IProcessContextRequirements_Flags_kNeedTempo
         | Steinberg_Vst_IProcessContextRequirements_Flags_kNeedTimeSignature | Steinberg_Vst_IProcessContextRequirements_Flags_kNeedTransportState;
}
static Steinberg_Vst_IProcessContextRequirementsVtbl REQ = { r_query, r_addref, r_release, r_needs };

/* ---------------------------------------------------------------- IEditController */
static tres API e_query(void *t, const Steinberg_TUID iid, void **out) { return query(FROM(t, ctl), iid, out); }
static uint32_t API e_addref(void *t) { return addref(FROM(t, ctl)); }
static uint32_t API e_release(void *t) { return release(FROM(t, ctl)); }
static tres API e_initialize(void *t, struct Steinberg_FUnknown *ctx) { return start(FROM(t, ctl)) ? Steinberg_kResultFalse : OK; }
static tres API e_terminate(void *t) { return OK; }
static tres API e_compstate(void *t, struct Steinberg_IBStream *s) { return OK; }   /* the component's state is ours already */
static tres API e_setstate(void *t, struct Steinberg_IBStream *s) { return OK; }
static tres API e_getstate(void *t, struct Steinberg_IBStream *s) { return OK; }
static int32_t API e_count(void *t) { return FROM(t, ctl)->in.numParams; }
static tres API e_info(void *t, int32_t i, struct Steinberg_Vst_ParameterInfo *p) {
    obj *o = FROM(t, ctl); if (i < 0 || i >= o->in.numParams) return Steinberg_kInvalidArgument;
    char name[PIPC_DATA], unit[PIPC_DATA];
    pstring(o, PV_GETPARAMNAME, i, name, sizeof name); pstring(o, PV_GETPARAMLABEL, i, unit, sizeof unit);
    if (!name[0]) snprintf(name, sizeof name, "Parameter %d", i + 1);
    memset(p, 0, sizeof *p); p->id = (uint32_t)i; u16(p->title, name); u16(p->shortTitle, name); u16(p->units, unit);
    p->stepCount = 0; p->defaultNormalizedValue = o->def[i]; p->unitId = 0; p->flags = strcmp(name, "-") ? Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate   /* "-": a slot the plug-in does not use */
             : Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly | Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden;
    return OK;
}
static tres API e_tostring(void *t, uint32_t id, double v, Steinberg_Vst_String128 s) {
    obj *o = FROM(t, ctl); if ((int32_t)id >= o->in.numParams) return Steinberg_kInvalidArgument;
    char b[PIPC_DATA];
    /* VST 2 shows only the current value: the plug-in's own text when the host asks about it, else the number */
    if (v == o->pv[id] || (float)v == getparam(o, (int)id)) { char lab[PIPC_DATA]; pstring(o, PV_GETPARAMDISPLAY, (int)id, b, sizeof b); pstring(o, PV_GETPARAMLABEL, (int)id, lab, sizeof lab);
        if (lab[0]) { size_t k = strlen(b); snprintf(b + k, sizeof b - k, " %s", lab); } }
    else snprintf(b, sizeof b, "%.3f", v);
    u16(s, b); return OK;
}
static tres API e_fromstring(void *t, uint32_t id, Steinberg_Vst_TChar *s, double *v) {
    char b[64]; int i = 0; for (; s[i] && i < 63; i++) b[i] = (char)s[i]; b[i] = 0;
    char *e; double x = strtod(b, &e); if (e == b) return Steinberg_kResultFalse;
    *v = x < 0 ? 0 : x > 1 ? 1 : x; return OK;
}
static double API e_toplain(void *t, uint32_t id, double v) { return v; }
static double API e_tonorm(void *t, uint32_t id, double v) { return v; }
static double API e_getnorm(void *t, uint32_t id) { obj *o = FROM(t, ctl); return (int32_t)id < o->in.numParams ? o->pv[id] : 0; }
static tres API e_setnorm(void *t, uint32_t id, double v) {
    obj *o = FROM(t, ctl); if ((int32_t)id >= o->in.numParams) return Steinberg_kInvalidArgument;
    o->pv[id] = v; return OK;   /* the processor applies it from the host's parameter changes */
}
static tres API e_handler(void *t, struct Steinberg_Vst_IComponentHandler *h) {
    obj *o = FROM(t, ctl); if (h) h->lpVtbl->addRef(h); if (o->handler) o->handler->lpVtbl->release(o->handler); o->handler = h; return OK;
}
static struct Steinberg_IPlugView *make_view(obj *o);
static struct Steinberg_IPlugView *API e_view(void *t, Steinberg_FIDString name) {
    obj *o = FROM(t, ctl);
    return name && !strcmp(name, "editor") && (o->in.flags & effFlagsHasEditor) ? make_view(o) : NULL;
}
static Steinberg_Vst_IEditControllerVtbl CTL = { e_query, e_addref, e_release, e_initialize, e_terminate, e_compstate, e_setstate,
    e_getstate, e_count, e_info, e_tostring, e_fromstring, e_toplain, e_tonorm, e_getnorm, e_setnorm, e_handler, e_view };

/* ---------------------------------------------------------------- the editor view */
static void note(void *ctx, const pipc_note *n) {   /* what the plug-in told its host, from the view's timer (main thread) */
    view3 *v = ctx; obj *o = v->o; struct Steinberg_Vst_IComponentHandler *h = o->handler;
    switch (n->kind) {
    case PN_AUTOMATE: if ((int32_t)n->index < o->in.numParams) o->pv[n->index] = n->value; if (h) h->lpVtbl->performEdit(h, (uint32_t)n->index, n->value); break;
    case PN_BEGIN: if (h) h->lpVtbl->beginEdit(h, (uint32_t)n->index); break;
    case PN_END: if (h) h->lpVtbl->endEdit(h, (uint32_t)n->index); break;
    case PN_SIZE: v->w = n->w; v->h = n->h;
        if (v->frame) { struct Steinberg_ViewRect r = {0, 0, n->w, n->h}; v->frame->lpVtbl->resizeView(v->frame, (struct Steinberg_IPlugView *)v, &r); } break;
    case PN_UPDATE: if (h) h->lpVtbl->restartComponent(h, Steinberg_Vst_RestartFlags_kParamValuesChanged); break;
    }
}
static int edrect(obj *o, int *w, int *h) {
    pipc_msg m; if (dispatch(o, effEditGetRect, 0, 0, 0, &m) == 0) return -1;
    int16_t r[4]; memcpy(r, m.data, sizeof r); *w = r[3] - r[1]; *h = r[2] - r[0]; return *w > 0 && *h > 0 ? 0 : -1;
}
#define V(t) ((view3 *)(t))
static tres API v_query(void *t, const Steinberg_TUID iid, void **out) {
    if (same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPlugView_iid)) { *out = t; V(t)->refs++; return OK; }
    *out = NULL; return NOIF;
}
static uint32_t API v_addref(void *t) { return (uint32_t)++V(t)->refs; }
static void v_close(view3 *v) {
    if (v->view) { dv_destroy(v->view); v->view = NULL; dispatch(v->o, effEditClose, 0, 0, 0, NULL); }
}
static uint32_t API v_release(void *t) {
    view3 *v = V(t); int r = --v->refs;
    if (r == 0) { v_close(v); if (v->o->view == v) v->o->view = NULL; release(v->o); free(v); }
    return (uint32_t)(r < 0 ? 0 : r);
}
static tres API v_platform(void *t, Steinberg_FIDString type) { return type && !strcmp(type, "NSView") ? OK : FALSE_; }
static tres API v_attached(void *t, void *parent, Steinberg_FIDString type) {
    view3 *v = V(t); if (!parent || v_platform(t, type) != OK) return FALSE_;
    v_close(v);
    pipc_msg m; if (dispatch(v->o, effEditOpen, 0, 0, 0, &m) == 0) return FALSE_;
    int16_t r[4]; memcpy(r, m.data, sizeof r); if (r[3] - r[1] > 0) { v->w = r[3] - r[1]; v->h = r[2] - r[0]; }
    v->view = dv_create(&v->o->c, v->w, v->h, note, v);
    if (!v->view) return FALSE_;
    dv_attach(v->view, parent); return OK;
}
static tres API v_removed(void *t) { v_close(V(t)); return OK; }
static tres API v_wheel(void *t, float d) { return FALSE_; }   /* input goes to the view itself (editview.m) */
static tres API v_keydown(void *t, Steinberg_char16 k, int16_t c, int16_t m) { return FALSE_; }
static tres API v_keyup(void *t, Steinberg_char16 k, int16_t c, int16_t m) { return FALSE_; }
static tres API v_getsize(void *t, struct Steinberg_ViewRect *r) { view3 *v = V(t); r->left = r->top = 0; r->right = v->w; r->bottom = v->h; return OK; }
static tres API v_onsize(void *t, struct Steinberg_ViewRect *r) { return OK; }
static tres API v_focus(void *t, Steinberg_TBool s) { return OK; }
static tres API v_setframe(void *t, struct Steinberg_IPlugFrame *f) { V(t)->frame = f; return OK; }
static tres API v_canresize(void *t) { return FALSE_; }
static tres API v_constraint(void *t, struct Steinberg_ViewRect *r) { view3 *v = V(t); r->right = r->left + v->w; r->bottom = r->top + v->h; return OK; }
static Steinberg_IPlugViewVtbl VIEW = { v_query, v_addref, v_release, v_platform, v_attached, v_removed, v_wheel, v_keydown, v_keyup,
    v_getsize, v_onsize, v_focus, v_setframe, v_canresize, v_constraint };
static struct Steinberg_IPlugView *make_view(obj *o) {
    view3 *v = calloc(1, sizeof *v); if (!v) return NULL;
    v->vt = &VIEW; v->o = o; v->refs = 1; addref(o);
    if (edrect(o, &v->w, &v->h)) { v->w = 400; v->h = 300; }
    o->view = v; return (struct Steinberg_IPlugView *)v;
}

/* ---------------------------------------------------------------- the factory */
static tres API f_query(void *t, const Steinberg_TUID iid, void **out);
static uint32_t API f_addref(void *t) { return 1; }
static uint32_t API f_release(void *t) { return 1; }
static tres API f_info(void *t, struct Steinberg_PFactoryInfo *i) {
    memset(i, 0, sizeof *i); snprintf(i->vendor, sizeof i->vendor, "%s", V3_VENDOR); snprintf(i->url, sizeof i->url, "https://nullmothsystems.com");
    i->flags = Steinberg_PFactoryInfo_FactoryFlags_kUnicode; return OK;
}
static int32_t API f_count(void *t) { return 1; }
static tres API f_class(void *t, int32_t i, struct Steinberg_PClassInfo *c) {
    if (i != 0) return Steinberg_kInvalidArgument;
    memset(c, 0, sizeof *c); cid_bytes(c->cid); c->cardinality = Steinberg_PClassInfo_ClassCardinality_kManyInstances;
    snprintf(c->category, sizeof c->category, "Audio Module Class"); snprintf(c->name, sizeof c->name, "%s", V3_NAME); return OK;
}
static tres API f_create(void *t, Steinberg_FIDString cid, Steinberg_FIDString iid, void **out) {
    Steinberg_TUID me; cid_bytes(me); *out = NULL;
    if (!same(cid, me)) return Steinberg_kInvalidArgument;
    obj *o = calloc(1, sizeof *o); if (!o) return Steinberg_kOutOfMemory;
    o->comp = &COMP; o->proc = &PROC; o->ctl = &CTL; o->req = &REQ; o->refs = 1; o->c.dead = 1;
    tres r = query(o, iid, out); release(o);   /* the reference query took is the caller's */
    return r;
}
static tres API f_class2(void *t, int32_t i, struct Steinberg_PClassInfo2 *c) {
    if (i != 0) return Steinberg_kInvalidArgument;
    memset(c, 0, sizeof *c); cid_bytes(c->cid); c->cardinality = Steinberg_PClassInfo_ClassCardinality_kManyInstances;
    snprintf(c->category, sizeof c->category, "Audio Module Class"); snprintf(c->name, sizeof c->name, "%s", V3_NAME);
    snprintf(c->subCategories, sizeof c->subCategories, "%s", V3_SUB); snprintf(c->vendor, sizeof c->vendor, "%s", V3_VENDOR);
    snprintf(c->version, sizeof c->version, "1.0.0"); snprintf(c->sdkVersion, sizeof c->sdkVersion, "VST 3.7"); return OK;
}
static tres API f_classw(void *t, int32_t i, struct Steinberg_PClassInfoW *c) {
    if (i != 0) return Steinberg_kInvalidArgument;
    memset(c, 0, sizeof *c); cid_bytes(c->cid); c->cardinality = Steinberg_PClassInfo_ClassCardinality_kManyInstances;
    snprintf(c->category, sizeof c->category, "Audio Module Class"); u16(c->name, V3_NAME);
    snprintf(c->subCategories, sizeof c->subCategories, "%s", V3_SUB); u16(c->vendor, V3_VENDOR);
    u16(c->version, "1.0.0"); u16(c->sdkVersion, "VST 3.7"); return OK;
}
static tres API f_host(void *t, struct Steinberg_FUnknown *ctx) { return OK; }
static Steinberg_IPluginFactory3Vtbl FACT = { f_query, f_addref, f_release, f_info, f_count, f_class, f_create, f_class2, f_classw, f_host };
static struct { Steinberg_IPluginFactory3Vtbl *vt; } factory = { &FACT };
static tres API f_query(void *t, const Steinberg_TUID iid, void **out) {
    if (same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPluginFactory_iid) || same(iid, Steinberg_IPluginFactory2_iid) || same(iid, Steinberg_IPluginFactory3_iid)) { *out = &factory; return OK; }
    *out = NULL; return NOIF;
}

__attribute__((visibility("default"))) void *GetPluginFactory(void) { return &factory; }
__attribute__((visibility("default"))) bool bundleEntry(CFBundleRef b) { return true; }
__attribute__((visibility("default"))) bool bundleExit(void) { return true; }
