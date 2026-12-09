/* The helper's half of the plug-in link (plugipc.h), shared by the two kinds of rewritten plug-in: an old 32-bit Mac
   VST 2 (m32/vsthost.c) and a 32-bit Windows VST 2 DLL (runtime/plughost.c). Each says how to call the plug-in's
   code and how its editor's window works (ph_platform); everything about the protocol is here.

   Threads, as a host has them:
   - the editor thread (ph_loop): answers the control channel, calls the plug-in's dispatcher, owns the editor's
     window and its events, and calls effEditIdle while the editor is open. A plug-in's own modal loop (a mouse drag,
     a menu) runs inside its event calls; those call ph_service, so the host's requests are still answered.
   - the audio thread: processing, parameters and MIDI, never held up by the editor.

   The plug-in's AEffect and everything it reads or writes is 32-bit (low memory); a pointer below is a 32-bit
   address unless it is a native pointer to the shared block. */
#pragma once
#include "plugipc.h"
#include <errno.h>
#include <stdint.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__   /* the macOS monotonic clock, for a helper built for Linux and rewritten (linux/plug/lxplug.c) */
static inline uint64_t ph_clock_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
#define clock_gettime_nsec_np(c) ph_clock_ns()
#define CLOCK_UPTIME_RAW 0
#endif

typedef struct {
    uint64_t (*call)(uint32_t fn, const uint32_t *args, uint32_t n);      /* cdecl call into the plug-in */
    float (*call_fp)(uint32_t fn, const uint32_t *args, uint32_t n);      /* the same, for a float result */
    void *(*alloc)(uint32_t n, int zero);                                 /* low memory the plug-in can read */
    void (*release)(void *p);
    void (*thread_init)(void);                  /* a native thread about to call plug-in code (may be NULL) */
    uint64_t (*ed_open)(void);                  /* the editor's parent: a WindowRef or HWND */
    void (*ed_opened)(int w, int h);            /* the plug-in has made its editor in it, this large */
    void (*ed_close)(void);
    void (*ed_input)(const pipc_input *in);     /* one event the host's view received */
    void (*ed_place)(int x, int y);             /* the host's view is now at this screen point (top left origin) */
    void (*pump)(void);                         /* the platform's events and timers, without waiting */
    /* a 64-bit plug-in (wide): its AEffect has 64-bit pointers and its functions are called directly */
    int wide;
    int64_t (*dispatch64)(uint64_t ae, int32_t op, int32_t index, int64_t value, uint64_t ptr, float opt);
    float (*get64)(uint64_t ae, int32_t i);
    void (*set64)(uint64_t ae, int32_t i, float v);
    void (*process64)(uint64_t ae, uint64_t fn, uint64_t ins, uint64_t outs, int32_t n);
    /* where a 32-bit plug-in's address 0 is in this process: NULL where its memory is the real low 4 GB (Intel), the
       base of its 4 GB window where the plug-in's code was lifted to arm64 (runtime/pe2.h P()) */
    uint8_t *base;
} ph_platform;

static ph_platform ph;
static pipc_shm *ph_sh;
static uint64_t ph_ae;                          /* the plug-in's AEffect */
static float ph_rate = 44100;
static uint32_t ph_block = 512;
static pthread_t ph_audio_thread;
static int ph_busy;                             /* a control request is being answered (no nested reads) */
static uint64_t ph_timeinfo;                    /* the VstTimeInfo handed to the plug-in */

/* AEffect fields, at their offsets in the 32-bit and the 64-bit layout */
enum { PH_MAGIC, PH_DISPATCHER, PH_PROCESS, PH_SETPARAM, PH_GETPARAM, PH_NPROGRAMS, PH_NPARAMS, PH_NIN, PH_NOUT, PH_FLAGS, PH_DELAY,
       PH_UNIQUEID, PH_VERSION, PH_PROCREPL };
static const uint8_t ph_off32[] = {0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 48, 72, 76, 80}, ph_off64[] = {0, 8, 16, 24, 32, 40, 44, 48, 52, 56, 80, 112, 116, 120};
static void *ph_p(uint64_t a);
static uint64_t ph_field(int f) {
    const uint8_t *p = (const uint8_t *)ph_p(ph_ae) + (ph.wide ? ph_off64 : ph_off32)[f];
    int fn = f == PH_DISPATCHER || f == PH_PROCESS || f == PH_SETPARAM || f == PH_GETPARAM || f == PH_PROCREPL;
    return ph.wide && fn ? *(const uint64_t *)p : *(const uint32_t *)p;
}
static uint32_t ph_f32(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
/* a plug-in address as a pointer here, and back: the same number on Intel; on arm64 a 32-bit plug-in's addresses are
   offsets in its 4 GB window (strings written to its buffers faulted at the bare address in audioMaster) */
static void *ph_p(uint64_t a) { return ph.wide || !ph.base ? (void *)(uintptr_t)a : (void *)(ph.base + (uint32_t)a); }
static uint64_t ph_a(const void *p) { return ph.wide || !ph.base || !p ? (uint64_t)(uintptr_t)p : (uint64_t)(uint32_t)((const uint8_t *)p - ph.base); }
static int ph_psize(void) { return ph.wide ? 8 : 4; }
static uint64_t ph_getptr(const void *at) { return ph.wide ? *(const uint64_t *)at : *(const uint32_t *)at; }
static void ph_putptr(void *at, uint64_t v) { if (ph.wide) *(uint64_t *)at = v; else *(uint32_t *)at = (uint32_t)v; }
static int64_t ph_dispatch(int32_t op, int32_t index, int64_t value, uint64_t ptr, float opt) {
    if (ph.wide) return ph.dispatch64(ph_ae, op, index, value, ptr, opt);
    uint32_t args[6] = {(uint32_t)ph_ae, (uint32_t)op, (uint32_t)index, (uint32_t)value, (uint32_t)ptr, ph_f32(opt)};
    return (int32_t)ph.call((uint32_t)ph_field(PH_DISPATCHER), args, 6);
}
static float ph_get_param(int i) { if (ph.wide) return ph.get64(ph_ae, i); uint32_t args[2] = {(uint32_t)ph_ae, (uint32_t)i}; return ph.call_fp((uint32_t)ph_field(PH_GETPARAM), args, 2); }
static void ph_set_param(int i, float v) { if (ph.wide) { ph.set64(ph_ae, i, v); return; } uint32_t args[3] = {(uint32_t)ph_ae, (uint32_t)i, ph_f32(v)}; ph.call((uint32_t)ph_field(PH_SETPARAM), args, 3); }
/* the buffers a block is processed in: arrays of channel pointers the plug-in reads, and the channels */
static void *ph_ins, *ph_outs; static float *ph_bin[PIPC_MAXCH], *ph_bout[PIPC_MAXCH];
static void ph_buffers(void) {
    if (ph_ins) return;
    ph_ins = ph.alloc((uint32_t)ph_psize() * PIPC_MAXCH, 1); ph_outs = ph.alloc((uint32_t)ph_psize() * PIPC_MAXCH, 1);
    for (int c = 0; c < PIPC_MAXCH; c++) {
        ph_bin[c] = ph.alloc(4 * PIPC_MAXFRAMES, 1); ph_bout[c] = ph.alloc(4 * PIPC_MAXFRAMES, 1);
        ph_putptr((uint8_t *)ph_ins + ph_psize() * c, ph_a(ph_bin[c])); ph_putptr((uint8_t *)ph_outs + ph_psize() * c, ph_a(ph_bout[c]));
    }
}
static void ph_process(uint32_t n) {
    uint64_t proc = (ph_field(PH_FLAGS) & (1 << 4)) && ph_field(PH_PROCREPL) ? ph_field(PH_PROCREPL) : ph_field(PH_PROCESS);
    if (ph.wide) { ph.process64(ph_ae, proc, ph_a(ph_ins), ph_a(ph_outs), (int32_t)n); return; }
    uint32_t args[4] = {(uint32_t)ph_ae, (uint32_t)ph_a(ph_ins), (uint32_t)ph_a(ph_outs), n};
    ph.call((uint32_t)proc, args, 4);
}
static void ph_note(int kind, int index, float value, int w, int h) {
    if (!ph_sh) return;
    pipc_note n = {kind, index, w, h, value};
    PIPC_PUSH(ph_sh, nt_w, nt_r, note, n);
}

/* ---- the plug-in's calls to its host (audioMaster); the platform's entry passes the arguments on ---- */
enum { amAutomate = 0, amVersion = 1, amCurrentId = 2, amIdle = 3, amGetTime = 7, amProcessEvents = 8, amIOChanged = 13,
       amSizeWindow = 15, amGetSampleRate = 16, amGetBlockSize = 17, amGetInputLatency = 18, amGetOutputLatency = 19,
       amGetCurrentProcessLevel = 23, amGetAutomationState = 24, amGetVendorString = 32, amGetProductString = 33,
       amGetVendorVersion = 34, amCanDo = 37, amGetLanguage = 38, amUpdateDisplay = 42, amBeginEdit = 43, amEndEdit = 44 };
static int64_t ph_master(int32_t op, int32_t index, int64_t value, uint64_t ptr, float opt) {
    switch (op) {
    case amAutomate: ph_note(PN_AUTOMATE, index, opt, 0, 0); return 0;
    case amVersion: return 2400;
    case amCurrentId: return ph_ae ? (int32_t)ph_field(PH_UNIQUEID) : 0;
    case amGetTime: {
        /* VstTimeInfo: samplePos, sampleRate, nanoSeconds, ppqPos, tempo, barStartPos, cycleStartPos, cycleEndPos
           (doubles), then timeSigNumerator, timeSigDenominator, smpteOffset, smpteFrameRate, samplesToNextClock, flags */
        if (!ph_timeinfo) ph_timeinfo = ph_a(ph.alloc(96, 1));
        double *d = ph_p(ph_timeinfo); int32_t *k = (int32_t *)(d + 8);
        pipc_time t = ph_sh ? ph_sh->time : (pipc_time){0};
        if (!t.valid) { t.sampleRate = ph_rate; t.tempo = 120; t.num = 4; t.den = 4; t.flags = 0; }
        d[0] = t.samplePos; d[1] = t.sampleRate > 0 ? t.sampleRate : ph_rate; d[2] = (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        d[3] = t.ppqPos; d[4] = t.tempo > 0 ? t.tempo : 120; d[5] = t.barStartPos; d[6] = t.cycleStart; d[7] = t.cycleEnd;
        k[0] = t.num > 0 ? t.num : 4; k[1] = t.den > 0 ? t.den : 4; k[2] = 0; k[3] = 0; k[4] = 0;
        /* nanos, ppq, tempo, bars and time signature are always filled in; playing/cycle come from the host */
        k[5] = (t.flags & 0x0f) | 1 << 8 | 1 << 9 | 1 << 10 | 1 << 11 | (t.flags & (1 << 12)) | 1 << 13;
        return (int64_t)ph_timeinfo; }
    case amIOChanged: return 0;
    case amSizeWindow:
        if (ph_sh && index > 0 && value > 0 && index <= PIPC_FBW && value <= PIPC_FBH) { ph_sh->ed_w = (uint32_t)index; ph_sh->ed_h = (uint32_t)value; ph_note(PN_SIZE, 0, 0, index, value); return 1; }
        return 0;
    case amGetSampleRate: return (int32_t)ph_rate;
    case amGetBlockSize: return (int32_t)ph_block;
    case amGetCurrentProcessLevel: return pthread_equal(pthread_self(), ph_audio_thread) ? 2 : 1;
    case amGetAutomationState: return 1;
    case amGetVendorString: if (ptr) strcpy(ph_p(ptr), "NullMoth"); return 1;
    case amGetProductString: if (ptr) strcpy(ph_p(ptr), "DAISY"); return 1;
    case amGetVendorVersion: return 1000;
    case amGetLanguage: return 1;
    case amCanDo: {
        const char *s = ptr ? ph_p(ptr) : "";
        static const char *yes[] = {"sendVstEvents", "sendVstMidiEvent", "sendVstTimeInfo", "receiveVstEvents", "receiveVstMidiEvent",
                                    "sizeWindow", "supplyIdle", "startStopProcess", 0};
        for (int i = 0; yes[i]; i++) if (!strcmp(s, yes[i])) return 1;
        return 0; }
    case amUpdateDisplay: ph_note(PN_UPDATE, 0, 0, 0, 0); return 1;
    case amBeginEdit: ph_note(PN_BEGIN, index, 0, 0, 0); return 1;
    case amEndEdit: ph_note(PN_END, index, 0, 0, 0); return 1;
    default: return 0;
    }
}

/* ---- one request, on either channel ---- */
static uint8_t *ph_buf;                         /* the control channel's string and struct buffer */
static int ph_editor_rect(int *w, int *h) {     /* effEditGetRect: the plug-in hands back a pointer to its ERect */
    uint64_t *slot = ph.alloc(8, 1); *slot = 0;
    ph_dispatch(PV_EDITGETRECT, 0, 0, ph_a(slot), 0);
    int ok = 0; uint64_t rp = ph_getptr(slot);
    if (rp) { int16_t *r = ph_p(rp); *h = r[2] - r[0]; *w = r[3] - r[1]; ok = *w > 0 && *h > 0; }
    ph.release(slot);
    if (ok) { if (*w > PIPC_FBW) *w = PIPC_FBW; if (*h > PIPC_FBH) *h = PIPC_FBH; }
    return ok;
}
static void ph_answer(pipc_msg *m, int audio) {
    m->ret = 0;
    if (!ph_ae && m->op != PIPC_QUIT) { m->op = -1; return; }
    pipc_shm *sh = ph_sh;
    switch (m->op) {
    case PIPC_INFO: {
        pipc_info in = {(int32_t)ph_field(PH_MAGIC), (int32_t)ph_field(PH_NPROGRAMS), (int32_t)ph_field(PH_NPARAMS), (int32_t)ph_field(PH_NIN),
                        (int32_t)ph_field(PH_NOUT), (int32_t)ph_field(PH_FLAGS), (int32_t)ph_field(PH_DELAY), (int32_t)ph_field(PH_UNIQUEID), (int32_t)ph_field(PH_VERSION)};
        if (!ph.ed_open) in.flags &= ~1;            /* no editor window on this platform: the host shows its own controls */
        memcpy(m->data, &in, sizeof in); m->len = sizeof in; break; }
    case PIPC_DISPATCH: {
        if (m->opcode == PV_EDITGETRECT) {
            int w = 0, h = 0; m->ret = ph_editor_rect(&w, &h);
            int16_t r[4] = {0, 0, (int16_t)h, (int16_t)w}; memcpy(m->data, r, 8); m->len = 8; break;
        }
        if (m->opcode == PV_EDITOPEN) {
            if (!ph.ed_open || !(ph_field(PH_FLAGS) & 1)) break;
            int w = 0, h = 0; ph_editor_rect(&w, &h);
            if (sh) { sh->ed_w = (uint32_t)(w > 0 ? w : 1); sh->ed_h = (uint32_t)(h > 0 ? h : 1); }
            uint64_t root = ph.ed_open();
            if (!root) break;
            m->ret = ph_dispatch(PV_EDITOPEN, 0, 0, root, 0);
            if (ph_editor_rect(&w, &h) && sh) { sh->ed_w = (uint32_t)w; sh->ed_h = (uint32_t)h; }   /* some know their size only once open */
            if (sh) sh->ed_open = 1;
            if (ph.ed_opened) ph.ed_opened(sh ? (int)sh->ed_w : w, sh ? (int)sh->ed_h : h);
            int16_t r[4] = {0, 0, (int16_t)(sh ? sh->ed_h : h), (int16_t)(sh ? sh->ed_w : w)}; memcpy(m->data, r, 8); m->len = 8;
            m->ret = 1; break;
        }
        if (m->opcode == PV_EDITCLOSE) {
            if (sh && sh->ed_open) { ph_dispatch(PV_EDITCLOSE, 0, 0, 0, 0); sh->ed_open = 0; if (ph.ed_close) ph.ed_close(); }
            break;
        }
        if (m->opcode == 19 /* effEditIdle */) break;   /* the helper idles its editor itself */
        uint8_t *buf = audio ? NULL : ph_buf; uint64_t ptr = 0;
        if (!audio && pipc_out_buffer(m->opcode)) { memset(buf, 0, PIPC_DATA); ptr = ph_a(buf); }
        else if (!audio && pipc_in_string(m->opcode)) { memcpy(buf, m->data, PIPC_DATA); buf[PIPC_DATA - 1] = 0; ptr = ph_a(buf); }
        else if (!audio && m->opcode == PV_SETCHUNK) { uint8_t *c = ph.alloc(m->len ? (uint32_t)m->len : 1, 0); memcpy(c, sh->chunk, (size_t)m->len); ptr = ph_a(c); }
        else if (!audio && m->opcode == PV_GETCHUNK) { ptr = ph_a(buf); memset(buf, 0, 8); }
        else if (m->opcode == PV_PROCESSEVENTS) {       /* 32-byte MIDI events: a VstEvents {numEvents, reserved, events[]} */
            int n = m->len / 32, ps = ph_psize(); uint8_t *ev = ph.alloc((uint32_t)(2 * ps + ps * n + 32 * n), 1);
            *(int32_t *)ev = n; uint8_t *body = ev + 2 * ps + ps * n; memcpy(body, sh->events, 32 * (size_t)n);
            for (int i = 0; i < n; i++) ph_putptr(ev + 2 * ps + ps * i, ph_a(body + 32 * i));
            ptr = ph_a(ev);
        }
        m->ret = ph_dispatch(m->opcode, m->index, m->value, ptr, m->opt);
        if (m->opcode == 10 /* effSetSampleRate */) ph_rate = m->opt;
        if (m->opcode == 11 /* effSetBlockSize */) ph_block = (uint32_t)m->value;
        if (!audio && pipc_out_buffer(m->opcode)) { memcpy(m->data, buf, PIPC_DATA); m->len = PIPC_DATA; }
        else if (!audio && m->opcode == PV_GETCHUNK) {    /* the plug-in hands back a pointer to its chunk and its size */
            uint64_t cp = ph_getptr(buf); uint32_t n = m->ret > 0 && (uint32_t)m->ret <= PIPC_CHUNK ? (uint32_t)m->ret : 0;
            if (cp && n) memcpy(sh->chunk, ph_p(cp), n); else n = 0;
            m->len = (int32_t)n; m->ret = n;
        } else if (!audio && m->opcode == PV_SETCHUNK) ph.release(ph_p(ptr));
        else if (m->opcode == PV_PROCESSEVENTS) ph.release(ph_p(ptr));
        break; }
    case PIPC_SETPARAM: ph_set_param(m->index, m->fval); break;
    case PIPC_GETPARAM: m->fval = ph_get_param(m->index); break;
    case PIPC_PROCESS: {
        ph_buffers();
        uint32_t n = (uint32_t)m->value > PIPC_MAXFRAMES ? PIPC_MAXFRAMES : (uint32_t)m->value;
        int nin = (int)ph_field(PH_NIN), nout = (int)ph_field(PH_NOUT);
        for (int c = 0; c < nin && c < PIPC_MAXCH; c++) memcpy(ph_bin[c], sh->in[c], 4 * n);
        for (int c = 0; c < nout && c < PIPC_MAXCH; c++) memset(ph_bout[c], 0, 4 * n);
        ph_process(n);
        /* subnormal samples become 0, as on a host's audio thread with flush-to-zero: a plug-in's decaying tail at
           near-zero gain left them (mda Delay, Airwindows ADClip7: clap-validator param-fuzz-bounds), and they cost a
           host's mixing time. NaN and infinity pass: they are the plug-in's own fault and must stay visible. */
        for (int c = 0; c < nout && c < PIPC_MAXCH; c++) {
            const uint32_t *src = (const uint32_t *)ph_bout[c]; uint32_t *dst = (uint32_t *)sh->out[c];
            for (uint32_t i = 0; i < n; i++) { uint32_t v = src[i]; dst[i] = (v & 0x7f800000u) || !(v & 0x007fffffu) ? v : (v & 0x80000000u); }
        }
        break; }
    case PIPC_QUIT: break;
    }
}

static int ph_rd(int fd, void *b, size_t n) { for (size_t d = 0; d < n;) { ssize_t r = read(fd, (char *)b + d, n - d); if (r < 0 && errno == EINTR) continue; if (r <= 0) return -1; d += (size_t)r; } return 0; }
static int ph_wr(int fd, const void *b, size_t n) { for (size_t d = 0; d < n;) { ssize_t r = write(fd, (const char *)b + d, n - d); if (r < 0 && errno == EINTR) continue; if (r <= 0) return -1; d += (size_t)r; } return 0; }

static void *ph_audio_main(void *x) {
    (void)x;
    if (ph.thread_init) ph.thread_init();
    pipc_msg m;
    while (!ph_rd(5, &m, sizeof m)) { ph_answer(&m, 1); if (ph_wr(6, &m, sizeof m)) break; }
    return NULL;
}

/* the host is gone or said goodbye: the editor goes first, then the plug-in, then the process */
static void ph_quit(void) {
    if (ph_sh && ph_sh->ed_open) { ph_dispatch(PV_EDITCLOSE, 0, 0, 0, 0); ph_sh->ed_open = 0; if (ph.ed_close) ph.ed_close(); }
    fflush(0); _exit(0);
}
/* one pending control request, if there is one; then the editor's input. Safe to call from inside the plug-in's own
   modal loops: the shim never sends a second control request before the first is answered. */
static int32_t ph_placed_x = INT32_MIN, ph_placed_y = INT32_MIN;
static void ph_service(int wait_ms) {
    if (ph_busy) return;
    struct pollfd p = {3, POLLIN, 0};
    if (poll(&p, 1, wait_ms) > 0) {
        pipc_msg m;
        if (ph_rd(3, &m, sizeof m)) ph_quit();
        if (m.op == PIPC_QUIT) { m.ret = 0; ph_wr(4, &m, sizeof m); ph_quit(); }
        ph_busy = 1; ph_answer(&m, 0); ph_busy = 0;
        if (ph_wr(4, &m, sizeof m)) ph_quit();
    }
    if (ph_sh && ph_sh->ed_open) {
        pipc_input in;
        int32_t x = ph_sh->ed_sx, y = ph_sh->ed_sy;    /* the host's view moved: the hidden window follows it (menus and pop-ups open there) */
        if ((x != ph_placed_x || y != ph_placed_y) && ph.ed_place) { ph_placed_x = x; ph_placed_y = y; ph.ed_place(x, y); }
        while (PIPC_POP(ph_sh, in_w, in_r, input, in)) if (ph.ed_input) ph.ed_input(&in);
    }
}

/* the editor thread: answers the host, keeps the editor alive. Returns when the host is gone. */
static void ph_loop(void) {
    uint64_t last_idle = 0;
    for (;;) {
        int open = ph_sh && ph_sh->ed_open;
        ph_service(open ? 5 : 100);
        if (!open) continue;
        if (ph.pump) ph.pump();
        uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (t - last_idle > 15000000) { last_idle = t; ph_dispatch(19 /* effEditIdle */, 0, 0, 0, 0); }
    }
}

/* the plug-in has been created (ae is its AEffect, or 0 when it would not open): serve the host until it goes */
/* inside a host nobody reads the helper's error output: it goes to ~/Library/Logs/DAISY/<plug-in>.log (started
   afresh when it passes 1 MB), so a plug-in that stops can say why */
#include <sys/stat.h>
static void ph_log_to_file(void) {
    const char *home = getenv("HOME"); if (!home) return;
    char dir[1024], path[1200], name[256] = "plug-in";
    snprintf(dir, sizeof dir, "%s/Library/Logs/DAISY", home); mkdir(dir, 0755);
    char exe[2048];
#ifdef __linux__   /* a rewritten Linux helper (linux/lxplug.c) */
    ssize_t xl = readlink("/proc/self/exe", exe, sizeof exe - 1); if (xl > 0) exe[xl] = 0;
    if (xl > 0) {
#else
    extern int _NSGetExecutablePath(char *, uint32_t *); uint32_t n = sizeof exe;
    if (!_NSGetExecutablePath(exe, &n)) {
#endif
        const char *b = strrchr(exe, '/'); snprintf(name, sizeof name, "%s", b ? b + 1 : exe); }
    char *h = strstr(name, "-host"); if (h && !h[5]) *h = 0;
    snprintf(path, sizeof path, "%s/%s.log", dir, name);
    struct stat st; int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | (stat(path, &st) == 0 && st.st_size > (1 << 20) ? O_TRUNC : 0), 0644);
    if (fd < 0) return;
    dup2(fd, 2); close(fd); setvbuf(stderr, NULL, _IOLBF, 0);
    time_t t = time(NULL); char ts[64]; strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&t));
    fprintf(stderr, "---- %s: %s started by a host\n", ts, name);
}
static int ph_serve(const char *shm_name, uint64_t ae) {
#ifdef __linux__
    int fd = fcntl(7, F_GETFD) >= 0 ? 7 : -1; (void)shm_name;   /* the shim hands the block over as fd 7 (plugclient.h) */
#else
    int fd = shm_open(shm_name, O_RDWR, 0);
#endif
    /* above 4 GB: the low 4 GB belong to the rewritten code, and its heap claims ranges there that a block the kernel
       happened to place low would be overlaid by (measured: mapped at 0x2319000, then read as zeros and faulted) */
    ph_sh = MAP_FAILED;
    for (uint64_t hint = 0x600000000ull; fd >= 0 && hint < 0x7f0000000000ull; hint += 0x100000000ull) {
        void *p = mmap((void *)(uintptr_t)hint, sizeof(pipc_shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) break;
        if ((uint64_t)(uintptr_t)p >= 0x100000000ull) { ph_sh = p; break; }
        munmap(p, sizeof(pipc_shm));
    }
    if (ph_sh == MAP_FAILED) { fprintf(stderr, "plug-in helper: shared memory %s: %s\n", shm_name, strerror(errno)); return 1; }
    close(fd);
    ph_ae = ae; if (ph_ae && ph_field(PH_MAGIC) != 0x56737450) ph_ae = 0;
    ph_buf = ph.alloc(PIPC_DATA + 16, 1);
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 8 << 20);
    pthread_create(&ph_audio_thread, &at, ph_audio_main, NULL);
    ph_loop();
    return 0;
}

/* The rewritten plug-in on its own (no host): open it, list it, run a 440 Hz sine through it. The converter reads
   the "vst:" lines (identity, flags, inputs); M32_VST_INFO=<file> also writes what a shim needs to describe the
   plug-in without starting it (an Audio Unit is opened by the system's sandboxed scanner, where no helper runs).
   M32_VST_FRAMES and M32_VST_PARAM=i:value adjust the run. */
#include <math.h>
static int ph_selftest(uint64_t ae) {
    ph_ae = ae;
    if (!ph_ae || ph_field(PH_MAGIC) != 0x56737450) { fprintf(stderr, "vst: the plug-in returned %#llx (no AEffect)\n", (unsigned long long)ph_ae); return 1; }
    int np = (int)ph_field(PH_NPARAMS), nin = (int)ph_field(PH_NIN), nout = (int)ph_field(PH_NOUT);
    uint32_t id = __builtin_bswap32((uint32_t)ph_field(PH_UNIQUEID));
    printf("vst: AEffect at %#llx, id %.4s, version %u, %d programs, %d parameters, %d in, %d out, flags %#x\n",
           (unsigned long long)ph_ae, (char *)&id, (uint32_t)ph_field(PH_VERSION), (int)ph_field(PH_NPROGRAMS), np, nin, nout, (uint32_t)ph_field(PH_FLAGS));
    char *buf = ph.alloc(256, 1);
    ph_dispatch(0 /* effOpen */, 0, 0, 0, 0);
    ph_dispatch(10 /* effSetSampleRate */, 0, 0, 0, ph_rate);
    ph_dispatch(11 /* effSetBlockSize */, 0, (int32_t)ph_block, 0, 0);
    ph_dispatch(45 /* effGetEffectName */, 0, 0, ph_a(buf), 0); printf("vst: name '%s'", buf); buf[0] = 0;
    ph_dispatch(47 /* effGetVendorString */, 0, 0, ph_a(buf), 0); printf(", vendor '%s'\n", buf);
    if (getenv("M32_VST_PARAM")) { int i; float v; if (sscanf(getenv("M32_VST_PARAM"), "%d:%f", &i, &v) == 2) ph_set_param(i, v); }
    for (int i = 0; i < np && i < 32; i++) {
        char name[64] = "", disp[64] = "", label[64] = "";
        buf[0] = 0; ph_dispatch(8, i, 0, ph_a(buf), 0); snprintf(name, sizeof name, "%s", buf);
        buf[0] = 0; ph_dispatch(7, i, 0, ph_a(buf), 0); snprintf(disp, sizeof disp, "%s", buf);
        buf[0] = 0; ph_dispatch(6, i, 0, ph_a(buf), 0); snprintf(label, sizeof label, "%s", buf);
        printf("vst:   param %d %-12s = %.3f (%s %s)\n", i, name, ph_get_param(i), disp, label);
    }
    FILE *inf = getenv("M32_VST_INFO") ? fopen(getenv("M32_VST_INFO"), "w") : NULL;
    if (inf) {
        fprintf(inf, "inputs %d\noutputs %d\nparams %d\ndelay %d\nflags %u\n", nin, nout, np, (int)ph_field(PH_DELAY),
                (uint32_t)(ph.ed_open ? ph_field(PH_FLAGS) : ph_field(PH_FLAGS) & ~1u));
        for (int i = 0; i < np; i++) { buf[0] = 0; ph_dispatch(8, i, 0, ph_a(buf), 0); buf[63] = 0; fprintf(inf, "param %d %f %s\n", i, ph_get_param(i), buf); }
        fclose(inf);
    }
    ph_dispatch(12 /* effMainsChanged */, 0, 1, 0, 0);
    uint32_t frames = getenv("M32_VST_FRAMES") ? (uint32_t)atoi(getenv("M32_VST_FRAMES")) : 44100;
    int ch = nin > nout ? nin : nout; if (ch < 1) ch = 1; if (ch > 8) ch = 8;
    ph_buffers();
    double ein = 0, eout = 0, peak = 0, diff = 0; uint64_t n = 0;
    for (uint32_t t = 0; t < frames; t += ph_block) {
        uint32_t len = frames - t < ph_block ? frames - t : ph_block;
        for (int c = 0; c < ch; c++) {
            float *x = ph_bin[c], *y = ph_bout[c];
            for (uint32_t i = 0; i < len; i++) { x[i] = 0.5f * sinf(2 * (float)M_PI * 440 * (t + i) / ph_rate); y[i] = 0; }
        }
        ph_process(len);
        for (uint32_t i = 0; i < len; i++) {
            float x = ph_bin[0][i], y = ph_bout[0][i];
            ein += x * x; eout += y * y; diff += (y - x) * (y - x); if (fabsf(y) > peak) peak = fabsf(y); n++;
        }
    }
    printf("vst: %llu frames: input RMS %.4f, output RMS %.4f, output peak %.4f, RMS of (output - input) %.4f\n",
           (unsigned long long)n, sqrt(ein / (n ? n : 1)), sqrt(eout / (n ? n : 1)), peak, sqrt(diff / (n ? n : 1)));
    ph_dispatch(12, 0, 0, 0, 0);
    ph_dispatch(1 /* effClose */, 0, 0, 0, 0);
    return 0;
}
