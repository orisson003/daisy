/* plugcheck: a converted plug-in, loaded the way a Mac host loads it, makes sound from sound.

   plugcheck vst2 <bundle.vst> | clap <bundle.clap>
   Feeds one second of a 440 Hz sine (stereo, 48 kHz, 512-frame blocks), then sets every parameter to a fixed
   pseudo-random value and feeds another second. Passes when every output sample is finite and the first second
   is not silent; prints the RMS in and out, the parameter count and the editor flag. The VST 3 and Audio Unit
   forms have their own checkers (Steinberg's validator, auval); VST 2 has none and CLAP's validator never
   checks that sound comes out. Build: clang -O1 -I m32/shim tests/plug/plugcheck.c -o plugcheck */
#include "clap/clap.h"
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SR = 48000, BL = 512, CH = 2 };
static float in[CH][BL], out[CH][BL];
static double rin, rout; static long nout, bad;
static unsigned seed = 12345;
static float rnd(void) { seed = seed * 1103515245u + 12345u; return (float)((seed >> 8) & 0xffff) / 65535.0f; }
static void fill(long blk) { for (int i = 0; i < BL; i++) { float v = 0.5f * sinf(2.0f * (float)M_PI * 440.0f * (float)(blk * BL + i) / SR); in[0][i] = in[1][i] = v; } }
static void tally(int count) {
    for (int c = 0; c < CH; c++) for (int i = 0; i < BL; i++) {
        if (!isfinite(out[c][i])) bad++;
        if (count) { rin += in[c][i] * in[c][i]; rout += out[c][i] * out[c][i]; nout++; }
    }
}

/* ---- VST 2 (64-bit layout, as m32/shim/vstshim.c) ---- */
typedef struct AEffect AEffect;
typedef intptr_t (*amc)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
struct AEffect {
    int32_t magic; intptr_t (*dispatcher)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
    void (*process)(AEffect *, float **, float **, int32_t); void (*setParameter)(AEffect *, int32_t, float);
    float (*getParameter)(AEffect *, int32_t); int32_t numPrograms, numParams, numInputs, numOutputs, flags;
    intptr_t resvd1, resvd2; int32_t initialDelay, realQualities, offQualities; float ioRatio; void *object, *user;
    int32_t uniqueID, version; void (*processReplacing)(AEffect *, float **, float **, int32_t);
    void (*processDoubleReplacing)(AEffect *, double **, double **, int32_t); char future[56];
};
static intptr_t master(AEffect *e, int32_t op, int32_t idx, intptr_t v, void *p, float o) { return op == 1 ? 2400 : 0; }  /* audioMasterVersion */
static int vst2(const char *bundle) {
    char path[4096]; const char *nm = strrchr(bundle, '/'); nm = nm ? nm + 1 : bundle;
    snprintf(path, sizeof path, "%s/Contents/MacOS/%.*s", bundle, (int)(strlen(nm) - 4), nm);
    void *h = dlopen(path, RTLD_NOW); if (!h) { printf("FAIL vst2: %s\n", dlerror()); return 1; }
    AEffect *(*entry)(amc) = (AEffect *(*)(amc))dlsym(h, "VSTPluginMain"); if (!entry) { printf("FAIL vst2: no VSTPluginMain\n"); return 1; }
    AEffect *e = entry(master); if (!e || e->magic != 0x56737450) { printf("FAIL vst2: no AEffect\n"); return 1; }
    e->dispatcher(e, 0, 0, 0, NULL, 0); e->dispatcher(e, 10, 0, 0, NULL, SR); e->dispatcher(e, 11, 0, BL, NULL, 0); e->dispatcher(e, 12, 0, 1, NULL, 0);
    float *ip[CH] = {in[0], in[1]}, *op[CH] = {out[0], out[1]};
    for (long b = 0; b < 2 * SR / BL; b++) {
        if (b == SR / BL) for (int i = 0; i < e->numParams; i++) e->setParameter(e, i, rnd());
        fill(b); memset(out, 0, sizeof out); e->processReplacing(e, ip, op, BL); tally(b < SR / BL);
    }
    int pr = 0; for (int i = 0; i < e->numParams; i++) { float v = e->getParameter(e, i); if (isfinite(v) && v >= 0 && v <= 1) pr++; }
    printf("vst2: %d params (%d read back in range), %d in / %d out, editor %s\n", e->numParams, pr, e->numInputs, e->numOutputs, (e->flags & 1) ? "yes" : "no");
    int np = e->numParams;   /* read before effClose: the plug-in frees its AEffect there */
    e->dispatcher(e, 12, 0, 0, NULL, 0); e->dispatcher(e, 1, 0, 0, NULL, 0);
    return pr != np;
}

/* ---- CLAP ---- */
static const void *hext(const clap_host_t *h, const char *id) { return NULL; }
static void hnop(const clap_host_t *h) {}
static clap_host_t HOST = { CLAP_VERSION_INIT, NULL, "plugcheck", "NullMoth", "", "1", hext, hnop, hnop, hnop };
typedef struct { uint32_t n; const clap_event_header_t **e; } evlist;   /* the events of one block */
static uint32_t isize(const clap_input_events_t *l) { return ((const evlist *)l->ctx)->n; }
static const clap_event_header_t *iget(const clap_input_events_t *l, uint32_t i) { const evlist *v = l->ctx; return i < v->n ? v->e[i] : NULL; }
static bool opush(const clap_output_events_t *l, const clap_event_header_t *e) { return true; }
static int clap(const char *bundle) {
    char path[4096]; const char *nm = strrchr(bundle, '/'); nm = nm ? nm + 1 : bundle;
    snprintf(path, sizeof path, "%s/Contents/MacOS/%.*s", bundle, (int)(strlen(nm) - 5), nm);
    void *h = dlopen(path, RTLD_NOW); if (!h) { printf("FAIL clap: %s\n", dlerror()); return 1; }
    const clap_plugin_entry_t *en = dlsym(h, "clap_entry"); if (!en || !en->init(bundle)) { printf("FAIL clap: no entry\n"); return 1; }
    const clap_plugin_factory_t *f = en->get_factory(CLAP_PLUGIN_FACTORY_ID);
    const clap_plugin_t *p = f->create_plugin(f, &HOST, f->get_plugin_descriptor(f, 0)->id);
    if (!p || !p->init(p)) { printf("FAIL clap: init\n"); return 1; }
    const clap_plugin_params_t *pa = p->get_extension(p, CLAP_EXT_PARAMS); uint32_t np = pa ? pa->count(p) : 0;
    if (!p->activate(p, SR, BL, BL) || !p->start_processing(p)) { printf("FAIL clap: activate\n"); return 1; }
    float *ib[CH] = {in[0], in[1]}, *ob[CH] = {out[0], out[1]};
    clap_audio_buffer_t ai = { ib, NULL, CH, 0, 0 }, ao = { ob, NULL, CH, 0, 0 };
    evlist el = { 0, NULL }; clap_input_events_t ie = { &el, isize, iget }; clap_output_events_t oe = { NULL, opush };
    clap_process_t pr = { -1, BL, NULL, &ai, &ao, 1, 1, &ie, &oe };
    clap_event_param_value_t *ev = calloc(np ? np : 1, sizeof *ev); const clap_event_header_t **evp = calloc(np ? np : 1, sizeof *evp);
    for (long b = 0; b < 2 * SR / BL; b++) {
        el.n = 0;
        if (b == SR / BL && np) {
            for (uint32_t i = 0; i < np; i++) {
                clap_param_info_t inf; pa->get_info(p, i, &inf);
                ev[i] = (clap_event_param_value_t){ { sizeof ev[i], 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0 }, inf.id, inf.cookie, -1, -1, -1, -1, inf.min_value + rnd() * (inf.max_value - inf.min_value) };
                evp[i] = &ev[i].header;
            }
            el.n = np; el.e = evp;
        }
        fill(b); memset(out, 0, sizeof out); pr.steady_time = b * BL;
        if (p->process(p, &pr) == CLAP_PROCESS_ERROR) { printf("FAIL clap: process error\n"); return 1; }
        tally(b < SR / BL);
    }
    int pr2 = 0; for (uint32_t i = 0; i < np; i++) { clap_param_info_t inf; double v; pa->get_info(p, i, &inf); if (pa->get_value(p, inf.id, &v) && isfinite(v) && v >= inf.min_value && v <= inf.max_value) pr2++; }
    printf("clap: %u params (%d read back in range)\n", np, pr2);
    if (pr2 != (int)np) return 1;
    p->stop_processing(p); p->deactivate(p); p->destroy(p); en->deinit();
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: plugcheck vst2|clap <bundle>\n"); return 2; }
    int r = !strcmp(argv[1], "vst2") ? vst2(argv[2]) : !strcmp(argv[1], "clap") ? clap(argv[2]) : 2;
    double ri = sqrt(rin / (nout ? nout : 1)), ro = sqrt(rout / (nout ? nout : 1));
    printf("rms in %.4f out %.4f, %ld non-finite samples\n", ri, ro, bad);
    int ok = r == 0 && bad == 0 && ro > 1e-4;
    printf("%s %s %s\n", ok ? "PASS" : "FAIL", argv[1], argv[2]); return !ok;
}
