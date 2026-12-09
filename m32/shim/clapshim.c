/* The CLAP plug-in a host loads for a converted plug-in, beside the VST 3, VST 2 and Audio Unit fronts (vst3shim.c,
   vstshim.c, aushim.c). Like them it has no audio code of its own: it starts the helper (the rewritten plug-in,
   plugclient.h) and speaks its protocol (VST 2's model: indexed parameters 0..1, MIDI events, a chunk, the plug-in's
   editor drawn by the helper and shown by editview.m). Parameter ids are the indexes. CLAP headers: m32/shim/clap
   (MIT, free-audio/clap 1.2.11).
   Build (convert.sh): clang -bundle -arch x86_64 -arch arm64 -DCL_NAME=... -DCL_VENDOR=... -DCL_ID=... -DCL_SYNTH=0|1
   clapshim.c editview.m -framework Cocoa -o <Name>.clap/Contents/MacOS/<Name> */
#include "clap/clap.h"
#include "plugclient.h"
#include "editview.h"
#include <math.h>
#include <stdbool.h>

#ifndef CL_NAME
#define CL_NAME "Converted plug-in"
#endif
#ifndef CL_VENDOR
#define CL_VENDOR "DAISY"
#endif
#ifndef CL_ID
#define CL_ID "systems.nullmoth.daisy.plugin"
#endif
#ifndef CL_SYNTH
#define CL_SYNTH 0
#endif

enum { effClose = 1, effSetSampleRate = 10, effSetBlockSize = 11, effMainsChanged = 12, effEditGetRect = 13, effEditOpen = 14,
       effEditClose = 15, effFlagsHasEditor = 1, effFlagsProgramChunks = 1 << 5 };
typedef struct { int32_t type, byteSize, deltaFrames, flags, noteLength, noteOffset; uint8_t midi[4]; int8_t detune; uint8_t offVel, r1, r2; } vstmidi;

typedef struct {
    clap_plugin_t plug; const clap_host_t *host; const clap_host_params_t *hparams;
    pclient c; pipc_info in; int started; float *pv, *def;   /* def: each parameter's value when the plug-in opened (its default) */
    void *view; int vw, vh;
    pthread_mutex_t lk; pipc_note pend[256]; int npend;   /* edits from the editor, for the next flush or process */
} cl;
#define CL(p) ((cl *)(p)->plugin_data)

static int32_t dispatch(cl *o, int op, int index, int64_t value, float opt, pipc_msg *out) {
    pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_DISPATCH; m.opcode = op; m.index = index; m.value = value; m.opt = opt;
    if (pc_call(&o->c, &m)) return 0;
    if (out) *out = m;
    return (int32_t)m.ret;
}
static void setparam(cl *o, int i, float v) { pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_SETPARAM; m.index = i; m.fval = v; pc_call(&o->c, &m); }
static float getparam(cl *o, int i) { pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_GETPARAM; m.index = i; return pc_call(&o->c, &m) ? 0 : m.fval; }
static void pstring(cl *o, int op, int i, char *buf, size_t n) {
    pipc_msg m; buf[0] = 0; if (dispatch(o, op, i, 0, 0, &m) >= 0) { m.data[PIPC_DATA - 1] = 0; snprintf(buf, n, "%s", (char *)m.data); }
}

/* ---------------------------------------------------------------- params */
static uint32_t p_count(const clap_plugin_t *p) { return (uint32_t)CL(p)->in.numParams; }
static bool p_info(const clap_plugin_t *p, uint32_t i, clap_param_info_t *info) {
    cl *o = CL(p); if ((int32_t)i >= o->in.numParams) return false;
    memset(info, 0, sizeof *info); info->id = i; info->flags = CLAP_PARAM_IS_AUTOMATABLE; info->min_value = 0; info->max_value = 1; info->default_value = o->def[i];
    char nm[PIPC_DATA]; pstring(o, PV_GETPARAMNAME, (int)i, nm, sizeof nm); if (!nm[0]) snprintf(nm, sizeof nm, "Parameter %u", i + 1);
    snprintf(info->name, sizeof info->name, "%s", nm);
    /* a slot the plug-in does not use names itself "-" (VST 2's convention: Airwindows Consolidated's unused slots,
       which it resets): hidden and read-only, as the plug-in's own CLAP marks them */
    if (!strcmp(nm, "-")) info->flags = CLAP_PARAM_IS_HIDDEN | CLAP_PARAM_IS_READONLY;
    return true;
}
static bool p_value(const clap_plugin_t *p, clap_id id, double *v) { cl *o = CL(p); if ((int32_t)id >= o->in.numParams) return false; *v = getparam(o, (int)id); return true; }
static bool p_totext(const clap_plugin_t *p, clap_id id, double v, char *out, uint32_t n) {
    cl *o = CL(p); if ((int32_t)id >= o->in.numParams || !n) return false;
    if (fabs(v - getparam(o, (int)id)) < 1e-6) {   /* VST 2 shows the current value only: the plug-in's own text then */
        char d[PIPC_DATA], l[PIPC_DATA]; pstring(o, PV_GETPARAMDISPLAY, (int)id, d, sizeof d); pstring(o, PV_GETPARAMLABEL, (int)id, l, sizeof l);
        snprintf(out, n, "%s%s%s", d, l[0] ? " " : "", l);
    } else snprintf(out, n, "%.3f", v);
    return true;
}
/* VST 2 has no text-to-value: offered for none (CLAP wants all or none; numbers alone failed "Off") */
static bool p_fromtext(const clap_plugin_t *p, clap_id id, const char *t, double *v) { return false; }
static void events_in(cl *o, const clap_input_events_t *in, uint8_t *midi, int *nmidi, int maxm);
static void events_out(cl *o, const clap_output_events_t *out);
static void p_flush(const clap_plugin_t *p, const clap_input_events_t *in, const clap_output_events_t *out) {
    cl *o = CL(p); int nm = 0; if (in) events_in(o, in, NULL, &nm, 0); if (out) events_out(o, out);
}
static const clap_plugin_params_t PARAMS = { p_count, p_info, p_value, p_totext, p_fromtext, p_flush };

/* ---------------------------------------------------------------- audio and note ports */
static uint32_t a_count(const clap_plugin_t *p, bool is_in) { cl *o = CL(p); return is_in ? o->in.numInputs > 0 : o->in.numOutputs > 0; }
static bool a_get(const clap_plugin_t *p, uint32_t i, bool is_in, clap_audio_port_info_t *info) {
    cl *o = CL(p); int n = is_in ? o->in.numInputs : o->in.numOutputs; if (i != 0 || n <= 0) return false;
    memset(info, 0, sizeof *info); info->id = 0; snprintf(info->name, sizeof info->name, "%s", is_in ? "Input" : "Output");
    info->flags = CLAP_AUDIO_PORT_IS_MAIN; info->channel_count = (uint32_t)n;
    info->port_type = n == 2 ? CLAP_PORT_STEREO : n == 1 ? CLAP_PORT_MONO : NULL; info->in_place_pair = CLAP_INVALID_ID; return true;
}
static const clap_plugin_audio_ports_t AUDIO = { a_count, a_get };
static uint32_t n_count(const clap_plugin_t *p, bool is_in) { return is_in ? 1 : 0; }
static bool n_get(const clap_plugin_t *p, uint32_t i, bool is_in, clap_note_port_info_t *info) {
    if (!is_in || i != 0) return false;
    memset(info, 0, sizeof *info); info->id = 0; info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
    info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI; snprintf(info->name, sizeof info->name, "MIDI In"); return true;
}
static const clap_plugin_note_ports_t NOTES = { n_count, n_get };
static uint32_t l_get(const clap_plugin_t *p) { return (uint32_t)CL(p)->in.initialDelay; }
static const clap_plugin_latency_t LATENCY = { l_get };

/* ---------------------------------------------------------------- state: "DSYC", kind (1 chunk, 2 floats), length, bytes */
static bool s_save(const clap_plugin_t *p, const clap_ostream_t *st) {
    cl *o = CL(p); if (!o->c.sh) return false;
    int32_t kind = 2, len; const void *data; float *pf = NULL;
    if (o->in.flags & effFlagsProgramChunks) {
        pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_DISPATCH; m.opcode = PV_GETCHUNK;
        if (!pc_call(&o->c, &m) && m.len > 0) { kind = 3; len = m.len; data = o->c.sh->chunk; goto out; }
    }
    pf = calloc(o->in.numParams > 0 ? o->in.numParams : 1, sizeof *pf);
    for (int i = 0; i < o->in.numParams; i++) pf[i] = getparam(o, i);
    len = 4 * o->in.numParams; data = pf;
out:;
    const void *parts[4] = {"DSYC", &kind, &len, data}; int64_t sizes[4] = {4, 4, 4, len}; bool ok = true;
    for (int k = 0; k < 4 && ok; k++) for (int64_t d = 0; d < sizes[k] && ok;) { int64_t w = st->write(st, (const uint8_t *)parts[k] + d, (uint64_t)(sizes[k] - d)); if (w <= 0) ok = false; else d += w; }
    /* kind 3: the chunk, then every parameter's value. A chunk need not hold them all: Airwindows Consolidated's
       leaves out its bypass and rounds a stepped one, so a reload changed them (clap-validator, Intel) */
    if (kind == 3 && ok) {
        int32_t n = o->in.numParams; float *v = calloc(n > 0 ? n : 1, sizeof *v);
        for (int i = 0; i < n; i++) v[i] = getparam(o, i);
        const void *q[2] = {&n, v}; int64_t qs[2] = {4, 4 * (int64_t)n};
        for (int k = 0; k < 2 && ok; k++) for (int64_t d = 0; d < qs[k] && ok;) { int64_t w = st->write(st, (const uint8_t *)q[k] + d, (uint64_t)(qs[k] - d)); if (w <= 0) ok = false; else d += w; }
        free(v);
    }
    free(pf); return ok;
}
static bool rd(const clap_istream_t *st, void *b, int64_t n) { for (int64_t d = 0; d < n;) { int64_t r = st->read(st, (uint8_t *)b + d, (uint64_t)(n - d)); if (r <= 0) return false; d += r; } return true; }
static bool s_load(const clap_plugin_t *p, const clap_istream_t *st) {
    cl *o = CL(p); char mg[4]; int32_t kind, len; if (!o->c.sh) return false;
    if (!rd(st, mg, 4) || memcmp(mg, "DSYC", 4) || !rd(st, &kind, 4) || !rd(st, &len, 4) || len < 0 || len > (int32_t)PIPC_CHUNK) return false;
    uint8_t *b = malloc(len ? len : 1); if (len && !rd(st, b, len)) { free(b); return false; }
    if (kind == 1 || kind == 3) {
        memcpy(o->c.sh->chunk, b, len); pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_DISPATCH; m.opcode = PV_SETCHUNK; m.value = len; m.len = len; pc_call(&o->c, &m);
        int32_t n; float v;
        if (kind == 3 && rd(st, &n, 4) && n == o->in.numParams)
            for (int i = 0; i < n && rd(st, &v, 4); i++) if (getparam(o, i) != v) setparam(o, i, v);
    }
    else for (int i = 0; i < len / 4 && i < o->in.numParams; i++) setparam(o, i, ((float *)b)[i]);
    for (int i = 0; i < o->in.numParams; i++) o->pv[i] = getparam(o, i);
    if (o->hparams) o->hparams->rescan(o->host, CLAP_PARAM_RESCAN_VALUES);   /* the host rereads them (required) */
    free(b); return true;
}
static const clap_plugin_state_t STATE = { s_save, s_load };

/* ---------------------------------------------------------------- the editor (Cocoa, embedded) */
static void note(void *ctx, const pipc_note *n) {   /* from the view's timer, main thread: kept for the next flush */
    cl *o = ctx;
    if (n->kind == PN_SIZE) { o->vw = n->w; o->vh = n->h; const clap_host_gui_t *g = o->host->get_extension(o->host, CLAP_EXT_GUI); if (g) g->request_resize(o->host, (uint32_t)n->w, (uint32_t)n->h); return; }
    if (n->kind != PN_AUTOMATE && n->kind != PN_BEGIN && n->kind != PN_END) return;
    pthread_mutex_lock(&o->lk); if (o->npend < 256) o->pend[o->npend++] = *n; pthread_mutex_unlock(&o->lk);
    if (o->hparams) o->hparams->request_flush(o->host);
}
static bool g_supported(const clap_plugin_t *p, const char *api, bool floating) { return !floating && api && !strcmp(api, CLAP_WINDOW_API_COCOA) && (CL(p)->in.flags & effFlagsHasEditor); }
static bool g_preferred(const clap_plugin_t *p, const char **api, bool *floating) { *api = CLAP_WINDOW_API_COCOA; *floating = false; return true; }
static bool g_size(const clap_plugin_t *p, uint32_t *w, uint32_t *h);
static bool g_create(const clap_plugin_t *p, const char *api, bool floating) { cl *o = CL(p); uint32_t w, h; if (!g_supported(p, api, floating)) return false; g_size(p, &w, &h); return true; }
static void g_destroy(const clap_plugin_t *p) { cl *o = CL(p); if (o->view) { dv_destroy(o->view); o->view = NULL; dispatch(o, effEditClose, 0, 0, 0, NULL); } }
static bool g_scale(const clap_plugin_t *p, double s) { return false; }
static bool g_size(const clap_plugin_t *p, uint32_t *w, uint32_t *h) {
    cl *o = CL(p);
    if (!o->vw) { pipc_msg m; if (dispatch(o, effEditGetRect, 0, 0, 0, &m)) { int16_t r[4]; memcpy(r, m.data, sizeof r); o->vw = r[3] - r[1]; o->vh = r[2] - r[0]; } }
    if (o->vw <= 0) { o->vw = 400; o->vh = 300; }
    *w = (uint32_t)o->vw; *h = (uint32_t)o->vh; return true;
}
static bool g_canresize(const clap_plugin_t *p) { return false; }
static bool g_hints(const clap_plugin_t *p, clap_gui_resize_hints_t *h) { return false; }
static bool g_adjust(const clap_plugin_t *p, uint32_t *w, uint32_t *h) { return g_size(p, w, h); }
static bool g_setsize(const clap_plugin_t *p, uint32_t w, uint32_t h) { return (int)w == CL(p)->vw && (int)h == CL(p)->vh; }
static bool g_parent(const clap_plugin_t *p, const clap_window_t *win) {
    cl *o = CL(p); if (!win || !win->cocoa) return false;
    g_destroy(p);
    pipc_msg m; if (dispatch(o, effEditOpen, 0, 0, 0, &m) == 0) return false;
    int16_t r[4]; memcpy(r, m.data, sizeof r); if (r[3] - r[1] > 0) { o->vw = r[3] - r[1]; o->vh = r[2] - r[0]; }
    o->view = dv_create(&o->c, o->vw, o->vh, note, o); if (!o->view) return false;
    dv_attach(o->view, win->cocoa); return true;
}
static bool g_transient(const clap_plugin_t *p, const clap_window_t *w) { return false; }
static void g_title(const clap_plugin_t *p, const char *t) {}
static bool g_show(const clap_plugin_t *p) { return true; }
static bool g_hide(const clap_plugin_t *p) { return true; }
static const clap_plugin_gui_t GUI = { g_supported, g_preferred, g_create, g_destroy, g_scale, g_size, g_canresize, g_hints, g_adjust,
    g_setsize, g_parent, g_transient, g_title, g_show, g_hide };

/* ---------------------------------------------------------------- events */
static void events_in(cl *o, const clap_input_events_t *in, uint8_t *midi, int *nmidi, int maxm) {
    for (uint32_t i = 0, n = in->size(in); i < n; i++) {
        const clap_event_header_t *h = in->get(in, i); if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
        if (h->type == CLAP_EVENT_PARAM_VALUE) {
            const clap_event_param_value_t *e = (const void *)h;
            if ((int32_t)e->param_id < o->in.numParams) { setparam(o, (int)e->param_id, (float)e->value); o->pv[e->param_id] = (float)e->value; }
            continue;
        }
        if (!midi || *nmidi >= maxm) continue;
        vstmidi v; memset(&v, 0, sizeof v); v.type = 1; v.byteSize = 32; v.deltaFrames = (int32_t)h->time; v.flags = 1;
        if (h->type == CLAP_EVENT_NOTE_ON || h->type == CLAP_EVENT_NOTE_OFF) {
            const clap_event_note_t *e = (const void *)h; if (e->key < 0) continue;
            int ch = e->channel < 0 ? 0 : e->channel & 15, vel = (int)lround(e->velocity * 127);
            if (h->type == CLAP_EVENT_NOTE_ON) { v.midi[0] = 0x90 | ch; v.midi[2] = vel < 1 ? 1 : vel > 127 ? 127 : vel; }
            else { v.midi[0] = 0x80 | ch; v.midi[2] = vel < 0 ? 0 : vel > 127 ? 127 : vel; }
            v.midi[1] = e->key & 127;
        } else if (h->type == CLAP_EVENT_MIDI) { const clap_event_midi_t *e = (const void *)h; memcpy(v.midi, e->data, 3); }
        else continue;
        memcpy(midi + 32 * (*nmidi)++, &v, 32);
    }
}
static void events_out(cl *o, const clap_output_events_t *out) {
    pipc_note pend[256]; int n;
    pthread_mutex_lock(&o->lk); n = o->npend; memcpy(pend, o->pend, sizeof *pend * n); o->npend = 0; pthread_mutex_unlock(&o->lk);
    for (int i = 0; i < n; i++) {
        if (pend[i].kind == PN_AUTOMATE) {
            clap_event_param_value_t e; memset(&e, 0, sizeof e);
            e.header = (clap_event_header_t){ sizeof e, 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0 };
            e.param_id = (clap_id)pend[i].index; e.note_id = -1; e.port_index = -1; e.channel = -1; e.key = -1; e.value = pend[i].value;
            out->try_push(out, &e.header);
        } else {
            clap_event_param_gesture_t e; memset(&e, 0, sizeof e);
            e.header = (clap_event_header_t){ sizeof e, 0, CLAP_CORE_EVENT_SPACE_ID, pend[i].kind == PN_BEGIN ? CLAP_EVENT_PARAM_GESTURE_BEGIN : CLAP_EVENT_PARAM_GESTURE_END, 0 };
            e.param_id = (clap_id)pend[i].index; out->try_push(out, &e.header);
        }
    }
}

/* ---------------------------------------------------------------- the plug-in */
static bool init(const clap_plugin_t *p) {
    cl *o = CL(p);
    if (pc_start(&o->c, (const void *)init)) return false;
    pipc_msg m; memset(&m, 0, sizeof m); m.op = PIPC_INFO;
    if (pc_call(&o->c, &m) || m.op != PIPC_INFO) { pc_stop(&o->c); return false; }
    memcpy(&o->in, m.data, sizeof o->in); o->started = 1;
    if (o->in.numInputs > PIPC_MAXCH) o->in.numInputs = PIPC_MAXCH;
    if (o->in.numOutputs > PIPC_MAXCH) o->in.numOutputs = PIPC_MAXCH;
    o->pv = calloc(o->in.numParams > 0 ? o->in.numParams : 1, sizeof *o->pv); o->def = calloc(o->in.numParams > 0 ? o->in.numParams : 1, sizeof *o->def);
    for (int i = 0; i < o->in.numParams; i++) o->def[i] = o->pv[i] = getparam(o, i);
    o->hparams = o->host->get_extension(o->host, CLAP_EXT_PARAMS);
    return true;
}
static void destroy(const clap_plugin_t *p) {
    cl *o = CL(p); g_destroy(p);
    if (o->started && !o->c.dead) dispatch(o, effClose, 0, 0, 0, NULL);
    pc_stop(&o->c); free(o->pv); free(o->def); pthread_mutex_destroy(&o->lk); free(o);
}
static bool activate(const clap_plugin_t *p, double rate, uint32_t minf, uint32_t maxf) {
    cl *o = CL(p); dispatch(o, effSetSampleRate, 0, 0, (float)rate, NULL); dispatch(o, effSetBlockSize, 0, maxf, 0, NULL); dispatch(o, effMainsChanged, 0, 1, 0, NULL); return true;
}
static void deactivate(const clap_plugin_t *p) { dispatch(CL(p), effMainsChanged, 0, 0, 0, NULL); }
static bool start_proc(const clap_plugin_t *p) { return true; }
static void stop_proc(const clap_plugin_t *p) {}
static void reset(const clap_plugin_t *p) {}
static clap_process_status process(const clap_plugin_t *p, const clap_process_t *pr) {
    cl *o = CL(p); pipc_shm *sh = o->c.sh; if (!sh) return CLAP_PROCESS_ERROR;
    int nm = 0; static __thread uint8_t midi[PIPC_EVENTS];
    if (pr->in_events) events_in(o, pr->in_events, midi, &nm, (int)(PIPC_EVENTS / 32));
    if (nm) { memcpy(sh->events, midi, 32 * (size_t)nm); pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_DISPATCH; m.opcode = PV_PROCESSEVENTS; m.len = 32 * nm; pc_call(&o->c, &m); }
    if (pr->out_events) events_out(o, pr->out_events);
    pipc_time t; memset(&t, 0, sizeof t);
    if (pr->transport) {   /* VST 2's transport bits: playing 2, cycle 4, recording 8; tempo, bars, signature valid */
        const clap_event_transport_t *x = pr->transport; uint32_t f = x->flags;
        t.tempo = x->tempo; t.ppqPos = (double)x->song_pos_beats / CLAP_BEATTIME_FACTOR; t.barStartPos = (double)x->bar_start / CLAP_BEATTIME_FACTOR;
        t.cycleStart = (double)x->loop_start_beats / CLAP_BEATTIME_FACTOR; t.cycleEnd = (double)x->loop_end_beats / CLAP_BEATTIME_FACTOR;
        t.num = x->tsig_num; t.den = x->tsig_denom;
        t.flags = (f & CLAP_TRANSPORT_IS_PLAYING ? 2 : 0) | (f & CLAP_TRANSPORT_IS_LOOP_ACTIVE ? 4 : 0) | (f & CLAP_TRANSPORT_IS_RECORDING ? 8 : 0)
                | (f & CLAP_TRANSPORT_HAS_BEATS_TIMELINE ? (1 << 9) | (1 << 11) | (1 << 12) : 0) | (f & CLAP_TRANSPORT_HAS_TEMPO ? 1 << 10 : 0)
                | (f & CLAP_TRANSPORT_HAS_TIME_SIGNATURE ? 1 << 13 : 0);
        t.valid = 1;
    }
    sh->time = t;
    float **in = pr->audio_inputs_count ? pr->audio_inputs[0].data32 : NULL, **out = pr->audio_outputs_count ? pr->audio_outputs[0].data32 : NULL;
    uint32_t ni = pr->audio_inputs_count ? pr->audio_inputs[0].channel_count : 0, no = pr->audio_outputs_count ? pr->audio_outputs[0].channel_count : 0;
    for (uint32_t done = 0; done < pr->frames_count;) {
        uint32_t n = pr->frames_count - done > PIPC_MAXFRAMES ? PIPC_MAXFRAMES : pr->frames_count - done;
        for (int c = 0; c < o->in.numInputs; c++) { if (in && (uint32_t)c < ni) memcpy(sh->in[c], in[c] + done, 4 * (size_t)n); else memset(sh->in[c], 0, 4 * (size_t)n); }
        pipc_msg m; memset(&m, 0, sizeof m - PIPC_DATA); m.op = PIPC_PROCESS; m.value = n;
        int ok = !pc_call(&o->c, &m);
        for (uint32_t c = 0; out && c < no; c++) for (uint32_t i = 0; i < n; i++) out[c][done + i] = ok && (int)c < o->in.numOutputs ? sh->out[c][i] : 0;
        done += n;
    }
    return CLAP_PROCESS_CONTINUE;
}
static const void *get_ext(const clap_plugin_t *p, const char *id) {
    if (!strcmp(id, CLAP_EXT_PARAMS)) return &PARAMS;
    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &AUDIO;
    if (!strcmp(id, CLAP_EXT_NOTE_PORTS)) return &NOTES;
    if (!strcmp(id, CLAP_EXT_STATE)) return &STATE;
    if (!strcmp(id, CLAP_EXT_LATENCY)) return &LATENCY;
    if (!strcmp(id, CLAP_EXT_GUI)) return &GUI;
    return NULL;
}
static void on_main(const clap_plugin_t *p) {}

static const char *FEATURES[] = { CL_SYNTH ? CLAP_PLUGIN_FEATURE_INSTRUMENT : CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CL_SYNTH ? CLAP_PLUGIN_FEATURE_SYNTHESIZER : CLAP_PLUGIN_FEATURE_STEREO, NULL };
static const clap_plugin_descriptor_t DESC = { CLAP_VERSION_INIT, CL_ID, CL_NAME, CL_VENDOR, "https://nullmothsystems.com", "", "", "1.0.0", "Converted by DAISY", FEATURES };

static uint32_t f_count(const clap_plugin_factory_t *f) { return 1; }
static const clap_plugin_descriptor_t *f_desc(const clap_plugin_factory_t *f, uint32_t i) { return i == 0 ? &DESC : NULL; }
static const clap_plugin_t *f_create(const clap_plugin_factory_t *f, const clap_host_t *host, const char *id) {
    if (!clap_version_is_compatible(host->clap_version) || strcmp(id, CL_ID)) return NULL;
    cl *o = calloc(1, sizeof *o); if (!o) return NULL;
    o->host = host; o->c.dead = 1; pthread_mutex_init(&o->lk, NULL);
    o->plug = (clap_plugin_t){ &DESC, o, init, destroy, activate, deactivate, start_proc, stop_proc, reset, process, get_ext, on_main };
    return &o->plug;
}
static const clap_plugin_factory_t FACTORY = { f_count, f_desc, f_create };
static bool e_init(const char *path) { return true; }
static void e_deinit(void) {}
static const void *e_factory(const char *id) { return !strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? &FACTORY : NULL; }
__attribute__((visibility("default"))) const clap_plugin_entry_t clap_entry = { CLAP_VERSION_INIT, e_init, e_deinit, e_factory };
