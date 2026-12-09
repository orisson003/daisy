/* presentationnative_cor3's itemization exports, which DirectWriteForwarder's TextAnalyzer::Itemize calls around
   DWrite's AnalyzeScript and AnalyzeNumberSubstitution:

   - CreateTextAnalysisSource(text, length, culture, factory, isRightToLeft, numberCulture, ignoreUserOverride,
     numberSubstitutionMethod, &source): an IDWriteTextAnalysisSource over the caller's text (not copied: the caller
     keeps it alive for the call, as its comment says), whose number substitution comes from the factory's
     CreateNumberSubstitution when a number culture is given;
   - CreateTextAnalysisSink(): an IDWriteTextAnalysisSink that keeps what the analyzer reports;
   - GetScriptAnalysisList(sink) / GetNumberSubstitutionList(sink): those reports as the linked lists TextItemizer.h
     walks, DWriteTextAnalysisNode<T> {T Value; UINT32 Range[2] (first, end); Node *Next}. They live until the sink's
     last Release; ItemProps copies the values it keeps. */
#ifndef DAISY_W32
#include <stdlib.h>
#include <string.h>
#include "w64.h"

typedef int32_t HR;
#define E_INVALIDARG_ ((HR)0x80070057)
#define E_OUTOFMEMORY_ ((HR)0x8007000E)
#define E_NOINTERFACE_ ((HR)0x80004002)
#define VT(o, i) ((*(void ***)(o))[i])
static void com_release(void *o) { if (o) GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))VT(o, 2)), 1, o); }
static void com_addref(void *o) { if (o) GCALL(uint32_t, ((WINAPI64 uint32_t (*)(void *))VT(o, 1)), 1, o); }
static const uint8_t unk[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
/* IDWriteTextAnalysisSource {688e1a58-5094-47c8-adc8-fbcea60ae92b}, IDWriteTextAnalysisSink {5810cd44-0ca0-4701-b3fa-bec5182ae4f6} */
static const uint8_t iid_src[16] = {0x58, 0x1a, 0x8e, 0x68, 0x94, 0x50, 0xc8, 0x47, 0xad, 0xc8, 0xfb, 0xce, 0xa6, 0x0a, 0xe9, 0x2b};
static const uint8_t iid_sink[16] = {0x44, 0xcd, 0x10, 0x58, 0xa0, 0x0c, 0x01, 0x47, 0xb3, 0xfa, 0xbe, 0xc5, 0x18, 0x2a, 0xe4, 0xf6};
static HR qi(void *t, const uint8_t *iid, void **o, const uint8_t *mine) {
    if (!o) return E_INVALIDARG_;
    *o = 0; if (!iid || (memcmp(iid, unk, 16) && memcmp(iid, mine, 16))) return E_NOINTERFACE_;
    __atomic_add_fetch((int32_t *)((void **)t + 1), 1, __ATOMIC_SEQ_CST); *o = t; return 0;
}
static WINAPI64 uint32_t addref(void *t) { return (uint32_t)__atomic_add_fetch((int32_t *)((void **)t + 1), 1, __ATOMIC_SEQ_CST); }

/* ---------------------------------------------------------------- the source */
typedef struct { void **vt; int32_t ref; const uint16_t *text; uint32_t len; uint16_t locale[86]; int rtl; void *numsub; } tsource;
static WINAPI64 HR src_qi(void *t, const uint8_t *iid, void **o) { return qi(t, iid, o, iid_src); }
static WINAPI64 uint32_t src_release(tsource *t) {
    int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST); if (!r) { com_release(t->numsub); free(t); } return (uint32_t)r;
}
static WINAPI64 HR src_at(tsource *t, uint32_t pos, const uint16_t **text, uint32_t *n) {
    if (!text || !n) return E_INVALIDARG_;
    if (pos < t->len) { *text = t->text + pos; *n = t->len - pos; } else { *text = 0; *n = 0; }
    return 0;
}
static WINAPI64 HR src_before(tsource *t, uint32_t pos, const uint16_t **text, uint32_t *n) {
    if (!text || !n) return E_INVALIDARG_;
    if (pos > 0 && pos <= t->len) { *text = t->text; *n = pos; } else { *text = 0; *n = 0; }
    return 0;
}
static WINAPI64 uint32_t src_dir(tsource *t) { return t->rtl ? 1 : 0; }   /* DWRITE_READING_DIRECTION */
static WINAPI64 HR src_locale(tsource *t, uint32_t pos, uint32_t *n, const uint16_t **loc) {
    if (!n || !loc) return E_INVALIDARG_;
    *n = pos < t->len ? t->len - pos : 0; *loc = t->locale; return 0;
}
static WINAPI64 HR src_numsub(tsource *t, uint32_t pos, uint32_t *n, void **ns) {
    if (!n || !ns) return E_INVALIDARG_;
    *n = pos < t->len ? t->len - pos : 0; *ns = t->numsub; com_addref(t->numsub); return 0;
}
static void *src_vt[] = {src_qi, addref, src_release, src_at, src_before, src_dir, src_locale, src_numsub};

W64(presentationnative_cor3, CreateTextAnalysisSource, HR, const uint16_t *text, uint32_t len, const uint16_t *culture, void *factory,
    int32_t rtl, const uint16_t *numculture, int32_t ignore, uint32_t method, void **out) {
    if (!out || (!text && len)) return E_INVALIDARG_;
    *out = 0;
    tsource *s = calloc(1, sizeof *s); if (!s) return E_OUTOFMEMORY_;
    s->vt = src_vt; s->ref = 1; s->text = text; s->len = len; s->rtl = (rtl & 0xff) != 0;
    for (int i = 0; culture && culture[i] && i < 85; i++) s->locale[i] = culture[i];
    if (numculture && factory) {   /* IDWriteFactory::CreateNumberSubstitution, slot 22 */
        HR hr = GCALL(HR, ((WINAPI64 HR (*)(void *, uint32_t, const uint16_t *, int32_t, void **))VT(factory, 22)), 5, factory, method, numculture, (ignore & 0xff) != 0, &s->numsub);
        if (hr) { free(s); return hr; }
    }
    *out = s; return 0;
}

/* ---------------------------------------------------------------- the sink and its lists */
typedef struct node { uint8_t value[8]; uint32_t range[2]; struct node *next; } node;   /* DWriteTextAnalysisNode<T>, T of 8 bytes */
typedef struct { void **vt; int32_t ref; node *scripts, **stail, *numsubs, **ntail; } tsink;
static WINAPI64 HR sink_qi(void *t, const uint8_t *iid, void **o) { return qi(t, iid, o, iid_sink); }
static WINAPI64 uint32_t sink_release(tsink *t) {
    int32_t r = __atomic_sub_fetch(&t->ref, 1, __ATOMIC_SEQ_CST);
    if (!r) {
        for (node *n = t->scripts, *x; n; n = x) { x = n->next; free(n); }
        for (node *n = t->numsubs, *x; n; n = x) { void *p; memcpy(&p, n->value, sizeof p); com_release(p); x = n->next; free(n); }
        free(t);
    }
    return (uint32_t)r;
}
static HR append(node ***tail, uint32_t pos, uint32_t len, const void *v) {
    node *n = calloc(1, sizeof *n); if (!n) return E_OUTOFMEMORY_;
    memcpy(n->value, v, 8); n->range[0] = pos; n->range[1] = pos + len; **tail = n; *tail = &n->next; return 0;
}
/* DWRITE_SCRIPT_ANALYSIS {UINT16 script; DWRITE_SCRIPT_SHAPES shapes}: 8 bytes */
static WINAPI64 HR sink_script(tsink *t, uint32_t pos, uint32_t len, const void *a) { if (!a) return E_INVALIDARG_; return append(&t->stail, pos, len, a); }
static WINAPI64 HR sink_ignore(tsink *t) { return 0; }   /* line breakpoints and bidi levels: WPF computes its own */
static WINAPI64 HR sink_numsub(tsink *t, uint32_t pos, uint32_t len, void *ns) {
    com_addref(ns); HR hr = append(&t->ntail, pos, len, &ns); if (hr) com_release(ns); return hr;
}
static void *sink_vt[] = {sink_qi, addref, sink_release, sink_script, sink_ignore, sink_ignore, sink_numsub};

W64(presentationnative_cor3, CreateTextAnalysisSink, void *, void) {
    tsink *s = calloc(1, sizeof *s); if (!s) return 0;
    s->vt = sink_vt; s->ref = 1; s->stail = &s->scripts; s->ntail = &s->numsubs; return s;
}
W64(presentationnative_cor3, GetScriptAnalysisList, void *, tsink *s) { return s ? s->scripts : 0; }
/* the same three for this layer's own layout (wpfpara.c): plain functions, since a game build keeps W64 ones static */
HR wpfitem_source(const uint16_t *text, uint32_t len, const uint16_t *culture, void *factory, int rtl, void **out) {
    return w_presentationnative_cor3_CreateTextAnalysisSource(text, len, culture, factory, rtl, 0, 0, 0, out);
}
void *wpfitem_sink(void) { return w_presentationnative_cor3_CreateTextAnalysisSink(); }
void *wpfitem_scripts(void *sink) { return sink ? ((tsink *)sink)->scripts : 0; }
W64(presentationnative_cor3, GetNumberSubstitutionList, void *, tsink *s) { return s ? s->numsubs : 0; }
#endif
