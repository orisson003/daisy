/* Sound for Linux programs: ALSA's PCM playback API (libasound.so.2) and PulseAudio's simple API (libpulse-simple.so.0,
   with pa_strerror from libpulse.so.0), answered by the layer itself on AudioQueue (docs/LINUX.md section 6). No Mac
   library has either API, so these are implementations, reached through the bridge like any bridged function
   (lx_bridge.c, host "self").

   One output stream per open device: the program's writes go into a ring of frames; an AudioQueue with three buffers of
   one period each pulls from it on its own thread (silence when the ring is empty, counted as an underrun) and plays
   them. A write blocks while the ring is full, as a blocking ALSA or PulseAudio stream does; drain waits until every
   written frame has been handed to the queue and played. Formats: unsigned 8-bit, signed 16 and 32-bit and float
   32-bit, little-endian, interleaved, 1 to 8 channels. Capture (snd_pcm_readi, pa_simple_read) answers an error.

   DAISY_AUDIO_MUTE=1 plays at volume 0 (the tests); DAISY_AUDIO_LOG=1 prints each stream's numbers when it closes:
   frames written, frames the queue played, buffers enqueued, underruns, and whether the queue was running. */
#include "lx.h"
#include <AudioToolbox/AudioToolbox.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct lx_pcm {
    AudioQueueRef q; AudioQueueBufferRef buf[3];
    unsigned rate, ch, bytes;                 /* bytes per sample */
    int fmt_float, fmt_unsigned;
    uint64_t period;                          /* frames per buffer */
    uint8_t *ring; uint64_t cap, head, tail;  /* frames; head - tail = frames waiting */
    uint64_t written, played, enqueued, underruns;
    unsigned seen_running;                    /* kAudioQueueProperty_IsRunning read as 1 while draining */
    int running, prepared, configured;
    pthread_mutex_t mu; pthread_cond_t cv;
    const char *api;
} lx_pcm;

static void fill(void *u, AudioQueueRef q, AudioQueueBufferRef b) {
    lx_pcm *p = u; unsigned fb = p->ch * p->bytes;
    pthread_mutex_lock(&p->mu);
    uint64_t want = p->period, have = p->head - p->tail, n = have < want ? have : want;
    uint8_t *o = b->mAudioData;
    for (uint64_t k = 0; k < n; k++) memcpy(o + k * fb, p->ring + ((p->tail + k) % p->cap) * fb, fb);
    if (n < want) { memset(o + n * fb, p->fmt_unsigned ? 0x80 : 0, (want - n) * fb); if (p->running) p->underruns++; }
    p->tail += n; p->played += n; p->enqueued++;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
    b->mAudioDataByteSize = (UInt32)(want * fb);
    AudioQueueEnqueueBuffer(q, b, 0, 0);
}

/* set the stream up: rate, channels, sample size and kind, period (frames per buffer, ~1/3 of the latency asked for) */
static int pcm_config(lx_pcm *p, unsigned rate, unsigned ch, unsigned bytes, int fl, int un, uint64_t latency_frames) {
    if (!rate || !ch || ch > 8 || !(bytes == 1 || bytes == 2 || bytes == 4)) return -EINVAL;
    if (p->q) { AudioQueueDispose(p->q, true); p->q = 0; }
    p->rate = rate; p->ch = ch; p->bytes = bytes; p->fmt_float = fl; p->fmt_unsigned = un;
    if (!latency_frames) latency_frames = rate / 10;
    p->period = latency_frames / 3 < 64 ? 64 : latency_frames / 3;
    p->cap = p->period * 4;
    free(p->ring); p->ring = calloc(p->cap, ch * bytes);
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = rate; f.mFormatID = kAudioFormatLinearPCM; f.mChannelsPerFrame = ch; f.mFramesPerPacket = 1;
    f.mBitsPerChannel = bytes * 8; f.mBytesPerFrame = f.mBytesPerPacket = ch * bytes;
    f.mFormatFlags = kAudioFormatFlagIsPacked | (fl ? kAudioFormatFlagIsFloat : un ? 0 : kAudioFormatFlagIsSignedInteger);
    OSStatus e = AudioQueueNewOutput(&f, fill, p, 0, 0, 0, &p->q);
    if (e) { fprintf(stderr, "linux: %s: AudioQueueNewOutput %d\n", p->api, (int)e); return -EIO; }
    if (getenv("DAISY_AUDIO_MUTE")) AudioQueueSetParameter(p->q, kAudioQueueParam_Volume, 0);
    for (int k = 0; k < 3; k++) AudioQueueAllocateBuffer(p->q, (UInt32)(p->period * ch * bytes), &p->buf[k]);
    p->configured = p->prepared = 1; p->running = 0;
    return 0;
}
static int pcm_start(lx_pcm *p) {
    if (p->running) return 0;
    for (int k = 0; k < 3; k++) fill(p, p->q, p->buf[k]);   /* prime the queue from what is written already */
    if (AudioQueueStart(p->q, 0)) return -EIO;
    p->running = 1; return 0;
}
static int64_t pcm_write(lx_pcm *p, const void *data, uint64_t frames) {
    if (!p->configured) return -77;            /* Linux's EBADFD: not set up yet */
    unsigned fb = p->ch * p->bytes; const uint8_t *s = data; uint64_t done = 0;
    while (done < frames) {
        pthread_mutex_lock(&p->mu);
        while (p->head - p->tail == p->cap && p->running) pthread_cond_wait(&p->cv, &p->mu);
        uint64_t room = p->cap - (p->head - p->tail), n = frames - done < room ? frames - done : room;
        for (uint64_t k = 0; k < n; k++) memcpy(p->ring + ((p->head + k) % p->cap) * fb, s + (done + k) * fb, fb);
        p->head += n; p->written += n; done += n;
        int full = p->head - p->tail == p->cap;
        pthread_mutex_unlock(&p->mu);
        /* the stream starts once the ring has filled (ALSA's default start threshold: the buffer) */
        if (full && !p->running && pcm_start(p)) return -EIO;
    }
    return (int64_t)frames;
}
static int pcm_drain(lx_pcm *p) {
    if (!p->configured) return 0;
    if (!p->running && p->head != p->tail && pcm_start(p)) return -EIO;
    struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 10;
    pthread_mutex_lock(&p->mu);
    while (p->head != p->tail && p->running) if (pthread_cond_timedwait(&p->cv, &p->mu, &until) == ETIMEDOUT) break;
    pthread_mutex_unlock(&p->mu);
    UInt32 run = 0, sz = sizeof run; AudioQueueGetProperty(p->q, kAudioQueueProperty_IsRunning, &run, &sz);
    if (run) p->seen_running = 1;
    if (p->running) AudioQueueStop(p->q, false);   /* plays what is enqueued, then stops */
    return 0;
}
static void pcm_log(lx_pcm *p) {
    if (!getenv("DAISY_AUDIO_LOG")) return;
    UInt32 run = 0, sz = sizeof run;
    if (p->q) AudioQueueGetProperty(p->q, kAudioQueueProperty_IsRunning, &run, &sz);
    fprintf(stderr, "linux audio: %s closed: %u Hz, %u channels, %u-bit%s, frames written %llu, played %llu, buffers enqueued %llu, underruns %llu, queue seen running %u, running at close %u\n",
            p->api, p->rate, p->ch, p->bytes * 8, p->fmt_float ? " float" : "", (unsigned long long)p->written,
            (unsigned long long)p->played, (unsigned long long)p->enqueued, (unsigned long long)p->underruns, p->seen_running, (unsigned)run);
}
static void pcm_free(lx_pcm *p) {
    pcm_log(p);
    if (p->q) AudioQueueDispose(p->q, true);
    free(p->ring); pthread_mutex_destroy(&p->mu); pthread_cond_destroy(&p->cv); free(p);
}
static lx_pcm *pcm_new(const char *api) {
    lx_pcm *p = calloc(1, sizeof *p); p->api = api;
    pthread_mutex_init(&p->mu, 0); pthread_cond_init(&p->cv, 0);
    return p;
}

/* ---------------------------------------------------------------- ALSA (alsa/pcm.h numbers) */
enum { SND_PCM_STREAM_PLAYBACK = 0, SND_PCM_ACCESS_RW_INTERLEAVED = 3,
       SND_PCM_FORMAT_U8 = 1, SND_PCM_FORMAT_S16_LE = 2, SND_PCM_FORMAT_S32_LE = 10, SND_PCM_FORMAT_FLOAT_LE = 14,
       SND_PCM_STATE_OPEN = 0, SND_PCM_STATE_SETUP = 1, SND_PCM_STATE_PREPARED = 2, SND_PCM_STATE_RUNNING = 3 };
typedef struct { int access, format; unsigned ch, rate; uint64_t period, buffer; } hwp;
static int fmt_bytes(int f, int *fl, int *un) {
    *fl = f == SND_PCM_FORMAT_FLOAT_LE; *un = f == SND_PCM_FORMAT_U8;
    return f == SND_PCM_FORMAT_U8 ? 1 : f == SND_PCM_FORMAT_S16_LE ? 2 : f == SND_PCM_FORMAT_S32_LE || f == SND_PCM_FORMAT_FLOAT_LE ? 4 : 0;
}
static int a_open(lx_pcm **out, const char *name, int stream, int mode) {
    (void)name; (void)mode;
    if (stream != SND_PCM_STREAM_PLAYBACK) return -ENOENT;     /* capture: not carried yet */
    *out = pcm_new("alsa"); return 0;
}
static int a_set_params(lx_pcm *p, int format, int access, unsigned ch, unsigned rate, int soft, unsigned latency_us) {
    (void)soft; int fl, un, b = fmt_bytes(format, &fl, &un);
    if (access != SND_PCM_ACCESS_RW_INTERLEAVED || !b) return -EINVAL;
    return pcm_config(p, rate, ch, (unsigned)b, fl, un, (uint64_t)rate * latency_us / 1000000);
}
static int a_hw_malloc(hwp **h) { *h = calloc(1, sizeof **h); (*h)->access = SND_PCM_ACCESS_RW_INTERLEAVED; (*h)->format = SND_PCM_FORMAT_S16_LE; (*h)->ch = 2; (*h)->rate = 48000; return 0; }
static void a_hw_free(hwp *h) { free(h); }
static int a_hw_any(lx_pcm *p, hwp *h) { (void)p; (void)h; return 0; }
static int a_hw_access(lx_pcm *p, hwp *h, int v) { (void)p; h->access = v; return v == SND_PCM_ACCESS_RW_INTERLEAVED ? 0 : -EINVAL; }
static int a_hw_format(lx_pcm *p, hwp *h, int v) { (void)p; int fl, un; h->format = v; return fmt_bytes(v, &fl, &un) ? 0 : -EINVAL; }
static int a_hw_channels(lx_pcm *p, hwp *h, unsigned v) { (void)p; h->ch = v; return v && v <= 8 ? 0 : -EINVAL; }
static int a_hw_channels_near(lx_pcm *p, hwp *h, unsigned *v) { (void)p; if (*v > 8) *v = 8; if (!*v) *v = 1; h->ch = *v; return 0; }
static int a_hw_rate(lx_pcm *p, hwp *h, unsigned v, int dir) { (void)p; (void)dir; h->rate = v; return 0; }
static int a_hw_rate_near(lx_pcm *p, hwp *h, unsigned *v, int *dir) { (void)p; if (dir) *dir = 0; h->rate = *v; return 0; }
static int a_hw_period_near(lx_pcm *p, hwp *h, uint64_t *v, int *dir) { (void)p; if (dir) *dir = 0; h->period = *v; return 0; }
static int a_hw_buffer_near(lx_pcm *p, hwp *h, uint64_t *v) { (void)p; h->buffer = *v; return 0; }
static int a_hw_apply(lx_pcm *p, hwp *h) {
    int fl, un, b = fmt_bytes(h->format, &fl, &un);
    uint64_t lat = h->buffer ? h->buffer : h->period ? h->period * 3 : h->rate / 10;
    int r = pcm_config(p, h->rate, h->ch, (unsigned)b, fl, un, lat);
    if (!r && h->period) { h->period = p->period; }
    return r;
}
static int a_hw_get_period(const hwp *h, uint64_t *v, int *dir) { if (dir) *dir = 0; *v = h->period ? h->period : h->rate / 30; return 0; }
static int a_hw_get_buffer(const hwp *h, uint64_t *v) { *v = h->buffer ? h->buffer : h->rate / 10; return 0; }
static int a_get_params(lx_pcm *p, uint64_t *buffer, uint64_t *period) { if (buffer) *buffer = p->cap; if (period) *period = p->period; return 0; }
static int a_sw_malloc(void **s) { *s = calloc(1, 64); return 0; }
static void a_sw_free(void *s) { free(s); }
static int a_ok(void) { return 0; }
static int a_prepare(lx_pcm *p) { p->prepared = 1; return 0; }
static int a_start(lx_pcm *p) { return pcm_start(p); }
static int64_t a_writei(lx_pcm *p, const void *d, uint64_t n) { return pcm_write(p, d, n); }
static int a_drain(lx_pcm *p) { return pcm_drain(p); }
static int a_drop(lx_pcm *p) {
    if (p->q && p->running) AudioQueueStop(p->q, true);
    pthread_mutex_lock(&p->mu); p->tail = p->head; p->running = 0; pthread_mutex_unlock(&p->mu); return 0;
}
static int a_close(lx_pcm *p) { if (p->running) pcm_drain(p); pcm_free(p); return 0; }
static int a_state(lx_pcm *p) { return p->running ? SND_PCM_STATE_RUNNING : p->prepared ? SND_PCM_STATE_PREPARED : p->configured ? SND_PCM_STATE_SETUP : SND_PCM_STATE_OPEN; }
static int64_t a_avail(lx_pcm *p) { pthread_mutex_lock(&p->mu); int64_t v = (int64_t)(p->cap - (p->head - p->tail)); pthread_mutex_unlock(&p->mu); return v; }
static int a_delay(lx_pcm *p, int64_t *d) { pthread_mutex_lock(&p->mu); *d = (int64_t)(p->head - p->tail + (p->running ? 2 * p->period : 0)); pthread_mutex_unlock(&p->mu); return 0; }
static int a_recover(lx_pcm *p, int err, int silent) { (void)p; (void)silent; return err == -32 || err == -86 ? 0 : err; }   /* Linux's EPIPE (underrun), ESTRPIPE (suspended) */
static int a_nonblock(lx_pcm *p, int v) { (void)p; (void)v; return 0; }
static const char *a_strerror(int e) { return e == 0 ? "Success" : strerror(e < 0 ? -e : e); }

/* ---------------------------------------------------------------- PulseAudio simple API (pulse/sample.h numbers) */
enum { PA_SAMPLE_U8 = 0, PA_SAMPLE_S16LE = 3, PA_SAMPLE_FLOAT32LE = 5, PA_SAMPLE_S32LE = 7, PA_STREAM_PLAYBACK = 1 };
typedef struct { int format; uint32_t rate; uint8_t channels; } pa_spec;      /* pa_sample_spec */
typedef struct { uint32_t maxlength, tlength, prebuf, minreq, fragsize; } pa_attr;
static lx_pcm *p_new(const char *server, const char *name, int dir, const char *dev, const char *sname,
                     const pa_spec *ss, const void *map, const pa_attr *attr, int *error) {
    (void)server; (void)name; (void)dev; (void)sname; (void)map;
    int b = ss->format == PA_SAMPLE_U8 ? 1 : ss->format == PA_SAMPLE_S16LE ? 2 : ss->format == PA_SAMPLE_FLOAT32LE || ss->format == PA_SAMPLE_S32LE ? 4 : 0;
    if (dir != PA_STREAM_PLAYBACK || !b) { if (error) *error = 3; return 0; }   /* PA_ERR_INVALID */
    lx_pcm *p = pcm_new("pulse");
    uint64_t lat = attr && attr->tlength != 0xffffffffu && attr->tlength ? attr->tlength / (b * ss->channels) : 0;
    if (pcm_config(p, ss->rate, ss->channels, (unsigned)b, ss->format == PA_SAMPLE_FLOAT32LE, ss->format == PA_SAMPLE_U8, lat)) {
        if (error) *error = 3; pcm_free(p); return 0;
    }
    if (error) *error = 0;
    return p;
}
static int p_write(lx_pcm *p, const void *d, size_t bytes, int *error) {
    int64_t r = pcm_write(p, d, bytes / (p->ch * p->bytes)); if (error) *error = r < 0 ? 1 : 0; return r < 0 ? -1 : 0;
}
static int p_drain(lx_pcm *p, int *error) { if (error) *error = 0; return pcm_drain(p) ? -1 : 0; }
static int p_flush(lx_pcm *p, int *error) { if (error) *error = 0; return a_drop(p); }
static uint64_t p_latency(lx_pcm *p, int *error) {
    int64_t d; a_delay(p, &d); if (error) *error = 0; return (uint64_t)d * 1000000ull / p->rate;
}
static int p_read(lx_pcm *p, void *d, size_t n, int *error) { (void)p; (void)d; (void)n; if (error) *error = 18; return -1; }   /* PA_ERR_NOTSUPPORTED */
static void p_free(lx_pcm *p) { if (p) { if (p->running) pcm_drain(p); pcm_free(p); } }
static const char *p_strerror(int e) { return e == 0 ? "OK" : e == 3 ? "Invalid argument" : e == 18 ? "Not supported" : "Unknown error code"; }

/* ---------------------------------------------------------------- the names */
static const struct { const char *lib, *name; void *fn; } table[] = {
    {"alsa", "snd_pcm_open", a_open}, {"alsa", "snd_pcm_set_params", a_set_params},
    {"alsa", "snd_pcm_hw_params_malloc", a_hw_malloc}, {"alsa", "snd_pcm_hw_params_free", a_hw_free},
    {"alsa", "snd_pcm_hw_params_any", a_hw_any}, {"alsa", "snd_pcm_hw_params_set_access", a_hw_access},
    {"alsa", "snd_pcm_hw_params_set_format", a_hw_format}, {"alsa", "snd_pcm_hw_params_set_channels", a_hw_channels},
    {"alsa", "snd_pcm_hw_params_set_channels_near", a_hw_channels_near}, {"alsa", "snd_pcm_hw_params_set_rate", a_hw_rate},
    {"alsa", "snd_pcm_hw_params_set_rate_near", a_hw_rate_near}, {"alsa", "snd_pcm_hw_params_set_period_size_near", a_hw_period_near},
    {"alsa", "snd_pcm_hw_params_set_buffer_size_near", a_hw_buffer_near}, {"alsa", "snd_pcm_hw_params", a_hw_apply},
    {"alsa", "snd_pcm_hw_params_get_period_size", a_hw_get_period}, {"alsa", "snd_pcm_hw_params_get_buffer_size", a_hw_get_buffer},
    {"alsa", "snd_pcm_get_params", a_get_params},
    {"alsa", "snd_pcm_sw_params_malloc", a_sw_malloc}, {"alsa", "snd_pcm_sw_params_free", a_sw_free},
    {"alsa", "snd_pcm_sw_params_current", a_ok}, {"alsa", "snd_pcm_sw_params_set_start_threshold", a_ok},
    {"alsa", "snd_pcm_sw_params_set_avail_min", a_ok}, {"alsa", "snd_pcm_sw_params", a_ok},
    {"alsa", "snd_pcm_prepare", a_prepare}, {"alsa", "snd_pcm_start", a_start}, {"alsa", "snd_pcm_writei", a_writei},
    {"alsa", "snd_pcm_drain", a_drain}, {"alsa", "snd_pcm_drop", a_drop}, {"alsa", "snd_pcm_close", a_close},
    {"alsa", "snd_pcm_state", a_state}, {"alsa", "snd_pcm_avail", a_avail}, {"alsa", "snd_pcm_avail_update", a_avail},
    {"alsa", "snd_pcm_delay", a_delay}, {"alsa", "snd_pcm_recover", a_recover}, {"alsa", "snd_pcm_nonblock", a_nonblock},
    {"alsa", "snd_strerror", a_strerror},
    {"pulse", "pa_simple_new", p_new}, {"pulse", "pa_simple_write", p_write}, {"pulse", "pa_simple_drain", p_drain},
    {"pulse", "pa_simple_flush", p_flush}, {"pulse", "pa_simple_get_latency", p_latency}, {"pulse", "pa_simple_read", p_read},
    {"pulse", "pa_simple_free", p_free}, {"pulse", "pa_strerror", p_strerror},
};
void *lx_audio_sym(const char *lib, const char *name) {
    for (unsigned k = 0; k < sizeof table / sizeof *table; k++)
        if (!strcmp(table[k].lib, lib) && !strcmp(table[k].name, name)) return table[k].fn;
    return 0;
}
