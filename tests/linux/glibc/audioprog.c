/* ALSA and the PulseAudio simple API built for Linux against Debian's libasound2-dev and libpulse-dev, run on the
   layer's own implementation of both on AudioQueue (linux/lx_audio.c). ALSA: open "default", set 48 kHz stereo S16
   with 100 ms latency, write 0.5 s of a known sine in periods, check the delay and the state, drain, close. Pulse: a
   44.1 kHz mono float32 stream, 0.25 s written, latency read, drained, freed. tests/linux/build.sh runs it muted
   (DAISY_AUDIO_MUTE) with DAISY_AUDIO_LOG, and compares the frames each stream says the queue played with what was
   written. BAD on a wrong value; last line "done", status 42. */
#include <alsa/asoundlib.h>
#include <pulse/simple.h>
#include <pulse/error.h>
#include <math.h>
#include <stdio.h>

int main(void) {
    snd_pcm_t *pcm; int e;
    if ((e = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0)) < 0) { printf("BAD snd_pcm_open: %s\n", snd_strerror(e)); return 1; }
    if ((e = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 100000)) < 0) { printf("BAD set_params: %s\n", snd_strerror(e)); return 1; }
    static short buf[1200 * 2];
    long total = 0;
    for (int period = 0; period < 20; period++) {
        for (int k = 0; k < 1200; k++) { short v = (short)(8000 * sin(2 * M_PI * 440 * (period * 1200 + k) / 48000.0)); buf[2 * k] = buf[2 * k + 1] = v; }
        snd_pcm_sframes_t n = snd_pcm_writei(pcm, buf, 1200);
        if (n != 1200) { printf("BAD writei gave %ld\n", (long)n); return 1; }
        total += n;
    }
    snd_pcm_sframes_t delay = -1; snd_pcm_delay(pcm, &delay);
    printf("alsa: wrote %ld frames, state %d, delay %ld frames\n", total, (int)snd_pcm_state(pcm), (long)delay);
    if (snd_pcm_state(pcm) != SND_PCM_STATE_RUNNING) printf("BAD alsa stream not running after 0.5 s written\n");
    if (delay < 0 || delay > 48000) printf("BAD alsa delay %ld\n", (long)delay);
    snd_pcm_drain(pcm); snd_pcm_close(pcm);

    pa_sample_spec ss = {PA_SAMPLE_FLOAT32LE, 44100, 1};
    int err = 0;
    pa_simple *s = pa_simple_new(NULL, "daisy-test", PA_STREAM_PLAYBACK, NULL, "tone", &ss, NULL, NULL, &err);
    if (!s) { printf("BAD pa_simple_new: %s\n", pa_strerror(err)); return 1; }
    static float f[11025];
    for (int k = 0; k < 11025; k++) f[k] = 0.25f * (float)sin(2 * M_PI * 660 * k / 44100.0);
    if (pa_simple_write(s, f, sizeof f, &err) < 0) printf("BAD pa_simple_write: %s\n", pa_strerror(err));
    pa_usec_t lat = pa_simple_get_latency(s, &err);
    printf("pulse: wrote 11025 frames, latency %llu us\n", (unsigned long long)lat);
    if (pa_simple_drain(s, &err) < 0) printf("BAD pa_simple_drain\n");
    pa_simple_free(s);
    printf("done\n");
    return 42;
}
