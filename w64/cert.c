/* crypt32's certificate stores, chains and the SSL chain policy, on the Mac's Security framework.
   Unity's engine checks every HTTPS server through these (its unitytls verifies a chain with CertGetCertificateChain
   and CertVerifyCertificateChainPolicy, and can load the ROOT store into its own TLS library): with them failing,
   no certificate was ever trusted and HTTPS from the game and from its scripts failed. The trust decision is the
   Mac's own (its anchors, its revocation and its rules for server certificates); the structures handed back have the
   Windows x64 layout, field by field. */
#include "w64.h"
#include <TargetConditionals.h>
#include <Security/Security.h>
#include <CommonCrypto/CommonDigest.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
int w64_wide(const uint16_t *, char *, int);
static void err(uint32_t e) { *(uint32_t *)(w64_teb() + 0x68) = e; }
#define CRYPT_E_NOT_FOUND 0x80092004u
#define CRYPT_E_EXISTS 0x80092005u
#define CRYPT_E_ASN1_BADTAG 0x8009310bu
#define E_INVALIDARG 0x80070057u
#define CERT_E_EXPIRED 0x800b0101u
#define CERT_E_UNTRUSTEDROOT 0x800b0109u
#define CERT_E_CHAINING 0x800b010au
#define CERT_E_CN_NO_MATCH 0x800b010fu
#define TRUST_E_CERT_SIGNATURE 0x80096004u

/* CERT_CONTEXT is the first member, so the pointer the program holds is the context itself */
typedef struct { uint32_t enc; uint8_t *pb; uint32_t cb; void *info; void *store; } wctx;
typedef struct { wctx w; int refs; SecCertificateRef sec; uint8_t info[256]; } cctx;   /* info: a zeroed CERT_INFO */
typedef struct { uint32_t magic; int refs; cctx **v; int n, cap; pthread_mutex_t m; } store;
#define STORE_MAGIC 0x52545343u
static pthread_mutex_t g_refm = PTHREAD_MUTEX_INITIALIZER;

static cctx *ctx_new(const uint8_t *pb, uint32_t cb) {
    CFDataRef d = CFDataCreate(0, pb, cb); if (!d) return 0;
    SecCertificateRef s = SecCertificateCreateWithData(0, d); CFRelease(d); if (!s) return 0;
    cctx *c = calloc(1, sizeof *c); uint8_t *copy = malloc(cb ? cb : 1);
    if (!c || !copy) { free(c); free(copy); CFRelease(s); return 0; }
    memcpy(copy, pb, cb); c->w.enc = 1; c->w.pb = copy; c->w.cb = cb; c->w.info = c->info; c->refs = 1; c->sec = s; return c;
}
static cctx *ctx_ref(cctx *c) { if (c) { pthread_mutex_lock(&g_refm); c->refs++; pthread_mutex_unlock(&g_refm); } return c; }
static void ctx_unref(cctx *c) {
    if (!c) return; pthread_mutex_lock(&g_refm); int r = --c->refs; pthread_mutex_unlock(&g_refm);
    if (r > 0) return; CFRelease(c->sec); free(c->w.pb); free(c);
}
static int same_der(const cctx *a, const cctx *b) { return a->w.cb == b->w.cb && !memcmp(a->w.pb, b->w.pb, a->w.cb); }
static store *st(void *h) { store *s = h; return s && s->magic == STORE_MAGIC ? s : 0; }
static void st_add(store *s, cctx *c) {   /* takes a reference */
    pthread_mutex_lock(&s->m);
    if (s->n == s->cap) { int nc = s->cap ? s->cap * 2 : 16; cctx **nv = realloc(s->v, sizeof *nv * (size_t)nc); if (!nv) { pthread_mutex_unlock(&s->m); ctx_unref(c); return; } s->v = nv; s->cap = nc; }
    c->w.store = s; s->v[s->n++] = c; pthread_mutex_unlock(&s->m);
}
/* the Mac's trusted roots, for a system store named ROOT (or AuthRoot) */
static void st_fill_roots(store *s) {
#if TARGET_OS_IOS
    (void)s; return;   /* iOS has no API that lists the system's trust anchors: the ROOT store stays empty */
#else
    CFArrayRef a = 0; if (SecTrustCopyAnchorCertificates(&a) != errSecSuccess || !a) return;
    for (CFIndex i = 0; i < CFArrayGetCount(a); i++) {
        CFDataRef d = SecCertificateCopyData((SecCertificateRef)CFArrayGetValueAtIndex(a, i)); if (!d) continue;
        cctx *c = ctx_new(CFDataGetBytePtr(d), (uint32_t)CFDataGetLength(d)); CFRelease(d); if (c) st_add(s, c);
    }
    CFRelease(a);
#endif
}
static store *st_new(const char *sysname) {
    store *s = calloc(1, sizeof *s); if (!s) return 0;
    s->magic = STORE_MAGIC; s->refs = 1; pthread_mutex_init(&s->m, 0);
    if (sysname && (!strcasecmp(sysname, "ROOT") || !strcasecmp(sysname, "AuthRoot"))) st_fill_roots(s);
    return s;   /* MY, CA, Trust, a memory or collection store: empty until the program adds to it */
}
/* CertOpenStore: the provider is a small number or a name. Memory (2), System A/W (9, 10) and the registry/collection
   ones (11, 13) are known; the parameter of a system store is its name. */
W64(crypt32, CertOpenStore, void *, const char *prov, uint32_t enc, void *hprov, uint32_t flags, const void *para) {
    uintptr_t p = (uintptr_t)prov; char name[64] = {0};
    if (p >= 0x10000) {
        if (!strcasecmp(prov, "System")) { if (para) w64_wide(para, name, sizeof name); }
        else if (strcasecmp(prov, "Memory") && strcasecmp(prov, "Collection")) { err(E_INVALIDARG); return 0; }
    } else if (p == 9) { if (para) strncpy(name, para, sizeof name - 1); }
    else if (p == 10 || p == 13) { if (para) w64_wide(para, name, sizeof name); }
    else if (p != 2 && p != 11) { err(E_INVALIDARG); return 0; }
    return st_new(name[0] ? name : 0);
}
W64(crypt32, CertOpenSystemStoreW, void *, void *hprov, const uint16_t *n) { char b[64] = {0}; if (n) w64_wide(n, b, sizeof b); return st_new(b); }
W64(crypt32, CertOpenSystemStoreA, void *, void *hprov, const char *n) { return st_new(n); }
W64(crypt32, CertCloseStore, int, void *h, uint32_t flags) {
    store *s = st(h); if (!s) return 1;
    pthread_mutex_lock(&g_refm); int r = --s->refs; pthread_mutex_unlock(&g_refm); if (r > 0) return 1;
    for (int i = 0; i < s->n; i++) { s->v[i]->w.store = 0; ctx_unref(s->v[i]); }
    free(s->v); s->magic = 0; pthread_mutex_destroy(&s->m); free(s); return 1;
}
W64(crypt32, CertDuplicateCertificateContext, void *, void *c) { return ctx_ref(c); }
W64(crypt32, CertFreeCertificateContext, int, void *c) { ctx_unref(c); return 1; }
/* dispositions: 1 new (an equal one is an error), 2 use the existing one, 3/5 replace, 4 always add, 6/7 add newer */
W64(crypt32, CertAddEncodedCertificateToStore, int, void *h, uint32_t enc, const uint8_t *pb, uint32_t cb, uint32_t disp, void **out) {
    if (out) *out = 0;
    cctx *c = pb ? ctx_new(pb, cb) : 0; if (!c) { err(CRYPT_E_ASN1_BADTAG); return 0; }
    store *s = st(h);
    if (!s) { if (out) *out = c; else ctx_unref(c); return 1; }
    if (disp != 4) {
        pthread_mutex_lock(&s->m); cctx *old = 0; int k = -1;
        for (int i = 0; i < s->n && !old; i++) if (same_der(s->v[i], c)) { old = s->v[i]; k = i; }
        if (old && disp == 1) { pthread_mutex_unlock(&s->m); ctx_unref(c); err(CRYPT_E_EXISTS); return 0; }
        if (old && (disp == 3 || disp == 5)) { s->v[k] = c; c->w.store = s; pthread_mutex_unlock(&s->m); old->w.store = 0; ctx_unref(old); if (out) *out = ctx_ref(c); return 1; }
        if (old) { pthread_mutex_unlock(&s->m); ctx_unref(c); if (out) *out = ctx_ref(old); return 1; }
        pthread_mutex_unlock(&s->m);
    }
    st_add(s, c); if (out) *out = ctx_ref(c); return 1;
}
W64(crypt32, CertAddCertificateContextToStore, int, void *h, wctx *c, uint32_t disp, void **out) {
    if (!c) { err(E_INVALIDARG); return 0; } return w_crypt32_CertAddEncodedCertificateToStore(h, 1, c->pb, c->cb, disp, out);
}
/* the store's entry after prev (prev is freed, as Windows does), referenced for the caller */
static cctx *st_next(store *s, cctx *prev, int (*match)(cctx *, const void *), const void *arg) {
    pthread_mutex_lock(&s->m); int i = 0;
    if (prev) { while (i < s->n && s->v[i] != prev) i++; i++; }
    cctx *r = 0; for (; i < s->n && !r; i++) if (!match || match(s->v[i], arg)) r = ctx_ref(s->v[i]);
    pthread_mutex_unlock(&s->m); if (prev) ctx_unref(prev); return r;
}
W64(crypt32, CertEnumCertificatesInStore, void *, void *h, void *prev) {
    store *s = st(h); if (!s) { err(E_INVALIDARG); return 0; }
    cctx *r = st_next(s, prev, 0, 0); if (!r) err(CRYPT_E_NOT_FOUND); return r;
}
static void sha1(const cctx *c, uint8_t o[20]) { CC_SHA1(c->w.pb, c->w.cb, o); }
typedef struct { uint32_t cb; const uint8_t *pb; } blob;   /* CRYPT_HASH_BLOB */
static int m_sha1(cctx *c, const void *a) { const blob *b = a; uint8_t h[20]; sha1(c, h); return b && b->cb == 20 && !memcmp(b->pb, h, 20); }
static int m_same(cctx *c, const void *a) { return a && same_der(c, a); }
static int m_subj(cctx *c, const void *a) {   /* the subject's display name contains the text, case ignored */
    CFStringRef n = SecCertificateCopySubjectSummary(c->sec); char b[512] = {0};
    if (n) { CFStringGetCString(n, b, sizeof b, kCFStringEncodingUTF8); CFRelease(n); }
    return a && strcasestr(b, a) != 0;
}
/* find types: any (0), SHA-1 hash (1 << 16), an existing context (13 << 16), subject text A/W (7 << 16 | 4 / 8 << 16 | 7);
   another type finds nothing, by its error code */
W64(crypt32, CertFindCertificateInStore, void *, void *h, uint32_t enc, uint32_t fl, uint32_t type, const void *para, void *prev) {
    store *s = st(h); if (!s) { err(E_INVALIDARG); return 0; }
    char sub[512]; cctx *r = 0;
    switch (type) {
    case 0: r = st_next(s, prev, 0, 0); break;
    case 1 << 16: r = st_next(s, prev, m_sha1, para); break;
    case 13 << 16: r = st_next(s, prev, m_same, para); break;
    case 7 << 16 | 4: r = st_next(s, prev, m_subj, para); break;
    case 8 << 16 | 7: if (para && w64_wide(para, sub, sizeof sub)) r = st_next(s, prev, m_subj, sub); else if (prev) ctx_unref(prev); break;
    default: if (prev) ctx_unref(prev);
    }
    if (!r) err(CRYPT_E_NOT_FOUND); return r;
}
/* properties: SHA-1 (3), MD5 (4) and SHA-256 (107) of the encoded certificate */
W64(crypt32, CertGetCertificateContextProperty, int, cctx *c, uint32_t id, uint8_t *pv, uint32_t *pcb) {
    if (!c || !pcb) { err(E_INVALIDARG); return 0; }
    uint8_t h[32]; uint32_t n;
    if (id == 3) { n = 20; CC_SHA1(c->w.pb, c->w.cb, h); }
    else if (id == 4) { n = 16;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CC_MD5(c->w.pb, c->w.cb, h);   /* the property Windows defines; an identifier, not a security decision */
#pragma clang diagnostic pop
    }
    else if (id == 107) { n = 32; CC_SHA256(c->w.pb, c->w.cb, h); }
    else { err(CRYPT_E_NOT_FOUND); return 0; }
    if (!pv) { *pcb = n; return 1; }
    if (*pcb < n) { *pcb = n; err(234); return 0; }   /* ERROR_MORE_DATA */
    memcpy(pv, h, n); *pcb = n; return 1;
}

/* ---- chains: CERT_CHAIN_CONTEXT, CERT_SIMPLE_CHAIN, CERT_CHAIN_ELEMENT in their Windows x64 layout */
typedef struct { uint32_t err, info; } trust;
typedef struct { uint32_t cb; void *ctx; trust t; void *rev, *iss, *app; const uint16_t *ext; } welem;
typedef struct { uint32_t cb; trust t; uint32_t n; welem **e; void *tl; int fresh; uint32_t freshtime; } wsimple;
typedef struct { uint32_t cb; trust t; uint32_t n; wsimple **c; uint32_t nlow; void **low; int fresh; uint32_t freshtime, flags; uint8_t id[16]; } wchain;
_Static_assert(offsetof(wctx, pb) == 8 && offsetof(wctx, store) == 32 && sizeof(wctx) == 40, "CERT_CONTEXT layout");
_Static_assert(offsetof(welem, ctx) == 8 && offsetof(welem, t) == 16 && offsetof(welem, ext) == 48 && sizeof(welem) == 56, "CERT_CHAIN_ELEMENT layout");
_Static_assert(offsetof(wsimple, n) == 12 && offsetof(wsimple, e) == 16 && sizeof(wsimple) == 40, "CERT_SIMPLE_CHAIN layout");
_Static_assert(offsetof(wchain, n) == 12 && offsetof(wchain, c) == 16 && offsetof(wchain, flags) == 48 && sizeof(wchain) == 72, "CERT_CHAIN_CONTEXT layout");
typedef struct {
    wchain w; wsimple s; wsimple *sp[1]; welem *ep[32]; welem e[32]; cctx *ec[32];
    CFArrayRef certs;   /* what the program presented: the leaf, then its additional store */
    CFDateRef when; int64_t oserr; int refs;
} chain;
_Static_assert(offsetof(chain, w) == 0, "the chain context is the first member");

/* CERT_TRUST_* error bits and the policy error for one evaluation's error code */
static uint32_t trust_bits(int64_t e) {
    if (!e) return 0;
    if (e == errSecCertificateExpired || e == errSecCertificateNotValidYet) return 0x1;      /* NOT_TIME_VALID */
    if (e == errSecCertificateRevoked) return 0x4;                                           /* IS_REVOKED */
    if (e == errSecInvalidSignature) return 0x8;                                             /* NOT_SIGNATURE_VALID */
    if (e == errSecCreateChainFailed) return 0x10000;            /* PARTIAL_CHAIN */
    return 0x20;                                                                             /* UNTRUSTED_ROOT */
}
static uint32_t policy_err(int64_t e) {
    if (!e) return 0;
    if (e == errSecHostNameMismatch) return CERT_E_CN_NO_MATCH;
    if (e == errSecCertificateExpired || e == errSecCertificateNotValidYet) return CERT_E_EXPIRED;
    if (e == errSecInvalidSignature) return TRUST_E_CERT_SIGNATURE;
    if (e == errSecCreateChainFailed) return CERT_E_CHAINING;
    return CERT_E_UNTRUSTEDROOT;
}
/* one evaluation of the presented certificates; anchors_too: the presented chain's own top is trusted as well */
static int64_t evaluate(CFArrayRef certs, SecPolicyRef pol, CFDateRef when, int anchors_too, CFArrayRef *chain_out) {
    SecTrustRef t = 0; if (SecTrustCreateWithCertificates(certs, pol, &t) != errSecSuccess || !t) return errSecInternalComponent;
    if (when) SecTrustSetVerifyDate(t, when);
    if (anchors_too) {
        CFIndex n = CFArrayGetCount(certs);
        CFArrayRef top = CFArrayCreate(0, (const void **)&(const void *){CFArrayGetValueAtIndex(certs, n - 1)}, 1, &kCFTypeArrayCallBacks);
        SecTrustSetAnchorCertificates(t, top); SecTrustSetAnchorCertificatesOnly(t, false); CFRelease(top);
    }
    CFErrorRef e = 0; int64_t r = SecTrustEvaluateWithError(t, &e) ? 0 : (e ? CFErrorGetCode(e) : errSecNotTrusted);
    if (e) CFRelease(e);
    if (chain_out) *chain_out = SecTrustCopyCertificateChain(t);
    CFRelease(t); return r;
}
static CFDateRef filetime_date(const uint64_t *ft) {   /* 100 ns since 1601 -> seconds since 2001 */
    if (!ft || !*ft) return 0; return CFDateCreate(0, (double)*ft / 1e7 - 11644473600.0 - 978307200.0);
}
W64(crypt32, CertGetCertificateChain, int, void *eng, cctx *leaf, const uint64_t *when, void *add, const void *para, uint32_t fl, void *res, chain **out) {
    if (!leaf || !out) { err(E_INVALIDARG); return 0; }
    *out = 0; chain *c = calloc(1, sizeof *c); if (!c) { err(14); return 0; }
    CFMutableArrayRef a = CFArrayCreateMutable(0, 0, &kCFTypeArrayCallBacks); CFArrayAppendValue(a, leaf->sec);
    store *s = st(add);
    if (s) { pthread_mutex_lock(&s->m); for (int i = 0; i < s->n; i++) if (!same_der(s->v[i], leaf)) CFArrayAppendValue(a, s->v[i]->sec); pthread_mutex_unlock(&s->m); }
    c->certs = a; c->when = filetime_date(when);
    SecPolicyRef pol = SecPolicyCreateBasicX509(); CFArrayRef built = 0;
    c->oserr = evaluate(a, pol, c->when, 0, &built); CFRelease(pol);
    uint32_t bits = trust_bits(c->oserr);
    /* the elements: the chain the Mac built (leaf first); the presented leaf when it built none */
    CFIndex n = built ? CFArrayGetCount(built) : 0; if (n > 32) n = 32;
    for (CFIndex i = 0; i < (n ? n : 1); i++) {
        cctx *ec = 0;
        if (n) { CFDataRef d = SecCertificateCopyData((SecCertificateRef)CFArrayGetValueAtIndex(built, i)); if (d) { ec = ctx_new(CFDataGetBytePtr(d), (uint32_t)CFDataGetLength(d)); CFRelease(d); } }
        if (!ec) ec = ctx_ref(leaf);
        c->ec[i] = ec; c->e[i].cb = sizeof(welem); c->e[i].ctx = ec; c->e[i].t.err = i == 0 ? bits & 0x1 : 0;
        c->ep[i] = &c->e[i]; c->s.n = (uint32_t)i + 1;
    }
    if (built) CFRelease(built);
    if (bits & 0x20 && c->s.n) c->e[c->s.n - 1].t.err |= 0x20;
    c->s.cb = sizeof(wsimple); c->s.t.err = bits; c->s.e = c->ep; c->sp[0] = &c->s;
    c->w.cb = sizeof(wchain); c->w.t.err = bits; c->w.n = 1; c->w.c = c->sp; c->w.flags = fl;
    c->refs = 1; *out = c; return 1;
}
W64(crypt32, CertFreeCertificateChain, void, chain *c) {
    if (!c) return;
    pthread_mutex_lock(&g_refm); int r = --c->refs; pthread_mutex_unlock(&g_refm); if (r > 0) return;
    for (uint32_t i = 0; i < c->s.n; i++) ctx_unref(c->ec[i]);
    if (c->certs) CFRelease(c->certs); if (c->when) CFRelease(c->when); free(c);
}
W64(crypt32, CertDuplicateCertificateChain, void *, chain *c) { if (c) { pthread_mutex_lock(&g_refm); c->refs++; pthread_mutex_unlock(&g_refm); } return c; }
/* CERT_CHAIN_POLICY_PARA { cbSize, dwFlags, pvExtraPolicyPara }; SSL_EXTRA_CERT_CHAIN_POLICY_PARA { cbSize, dwAuthType
   (1 client, 2 server), fdwChecks, pwszServerName }; CERT_CHAIN_POLICY_STATUS { cbSize, dwError, lChainIndex,
   lElementIndex, pvExtraPolicyStatus } */
typedef struct { uint32_t cb, flags; const void *extra; } wppara;
typedef struct { uint32_t cb, auth, checks; const uint16_t *server; } wssl;
typedef struct { uint32_t cb, error; int32_t chain, elem; void *extra; } wpstatus;
_Static_assert(offsetof(wppara, extra) == 8 && offsetof(wssl, server) == 16 && offsetof(wpstatus, extra) == 16, "policy structures");
/* policies: BASE (1) and BASIC_CONSTRAINTS (5) answer from the chain; SSL (4) evaluates again with the server name */
W64(crypt32, CertVerifyCertificateChainPolicy, int, const char *oid, chain *c, const wppara *para, wpstatus *status) {
    if (!c || !status) { err(E_INVALIDARG); return 0; }
    uintptr_t o = (uintptr_t)oid; uint32_t pflags = para ? para->flags : 0, e;
    status->chain = status->elem = -1;
    if (o == 4) {
        const wssl *x = para ? para->extra : 0; char host[512] = {0};
        if (x && x->server) w64_wide(x->server, host, sizeof host);
        uint32_t checks = x ? x->checks : 0;
        int no_name = (checks & 0x1000) || (pflags & 0x40) || !host[0];               /* IGNORE_CERT_CN_INVALID */
        int any_ca = (checks & 0x100) || (pflags & 0x10);                             /* IGNORE_UNKNOWN_CA, ALLOW_UNKNOWN_CA */
        int any_date = (checks & 0x2000) || (pflags & 0x7);                           /* IGNORE_CERT_DATE_INVALID, NOT_TIME_VALID */
        int server = !x || x->auth != 1;
        int64_t r = 0;
        /* an unknown root the caller accepts: evaluated again with the presented chain's own top trusted, so the server
           name and the dates are still checked */
        for (int anchors_too = 0; anchors_too < 2; anchors_too++) {
            CFStringRef h = no_name ? 0 : CFStringCreateWithCString(0, host, kCFStringEncodingUTF8);
            SecPolicyRef pol = SecPolicyCreateSSL(server, h); if (h) CFRelease(h);
            r = evaluate(c->certs, pol, c->when, anchors_too, 0); CFRelease(pol);
            if (!(policy_err(r) == CERT_E_UNTRUSTEDROOT && any_ca)) break;
        }
        e = policy_err(r);
        if (e == CERT_E_EXPIRED && any_date) e = 0;
    } else if (o == 1 || o == 5 || o == 2) {
        e = policy_err(c->oserr);
        if (e == CERT_E_UNTRUSTEDROOT && (pflags & 0x10)) e = 0;
        if (e == CERT_E_EXPIRED && (pflags & 0x7)) e = 0;
    } else { err(E_INVALIDARG); return 0; }
    status->error = e; if (e) status->chain = status->elem = 0;
    return 1;
}
