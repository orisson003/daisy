/* crypt32's stores, chains and SSL policy (w64/cert.c, built with DAISY_MANAGED: plain Mac calls), as Unity's
   unitytls drives them for an HTTPS server. Arms:
     the ROOT system store enumerates the Mac's trusted roots, each one encoded DER
     a trusted root as the leaf: CertGetCertificateChain has no error bits, the BASE policy passes
     negative: a self-signed server certificate is an untrusted root under the SSL policy (CERT_E_UNTRUSTEDROOT)
     the same certificate with unknown roots allowed passes for its own name
     ... and still fails for another name (CERT_E_CN_NO_MATCH): the name is checked after the root is accepted
     an additional store's certificate is found again by its SHA-1, and the context layout is Windows x64
   Run: tests/unity/cert_test.sh */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t g_teb[0x100];
uint8_t *w64_teb(void) { return g_teb; }
int w64_wide(const uint16_t *w, char *o, int n) { int i = 0; for (; w[i] && i < n - 1; i++) o[i] = (char)w[i]; o[i] = 0; return 1; }
typedef struct { uint32_t enc; uint8_t *pb; uint32_t cb; void *info; void *store; } wctx;
typedef struct { uint32_t err, info; } trust;
typedef struct { uint32_t cb; trust t; uint32_t n; void **c; } wchain;
typedef struct { uint32_t cb, flags; const void *extra; } wppara;
typedef struct { uint32_t cb, auth, checks; const uint16_t *server; } wssl;
typedef struct { uint32_t cb, error; int32_t chain, elem; void *extra; } wpstatus;
void *w_crypt32_CertOpenStore(const char *, uint32_t, void *, uint32_t, const void *);
void *w_crypt32_CertOpenSystemStoreW(void *, const uint16_t *);
int w_crypt32_CertCloseStore(void *, uint32_t);
void *w_crypt32_CertEnumCertificatesInStore(void *, void *);
int w_crypt32_CertAddEncodedCertificateToStore(void *, uint32_t, const uint8_t *, uint32_t, uint32_t, void **);
int w_crypt32_CertFreeCertificateContext(void *);
void *w_crypt32_CertFindCertificateInStore(void *, uint32_t, uint32_t, uint32_t, const void *, void *);
int w_crypt32_CertGetCertificateContextProperty(void *, uint32_t, uint8_t *, uint32_t *);
int w_crypt32_CertGetCertificateChain(void *, void *, const uint64_t *, void *, const void *, uint32_t, void *, wchain **);
void w_crypt32_CertFreeCertificateChain(wchain *);
int w_crypt32_CertVerifyCertificateChainPolicy(const char *, wchain *, const wppara *, wpstatus *);
static int failed;
static void arm(const char *name, int ok, const char *fmt, long a, long b) { printf("%s %s (", ok ? "ok  " : "FAIL", name); printf(fmt, a, b); printf(")\n"); failed += !ok; }
static uint8_t *slurp(const char *p, uint32_t *n) { FILE *f = fopen(p, "rb"); if (!f) return 0; static uint8_t b[1 << 16]; *n = (uint32_t)fread(b, 1, sizeof b, f); fclose(f); uint8_t *o = malloc(*n); memcpy(o, b, *n); return o; }
static const uint16_t *W(const char *s) { static uint16_t b[4][256]; static int k; uint16_t *o = b[k++ & 3]; int i = 0; for (; s[i]; i++) o[i] = (uint8_t)s[i]; o[i] = 0; return o; }
static uint32_t ssl(void *leaf, void *extra_store, const char *host, uint32_t checks) {
    wchain *ch = 0; w_crypt32_CertGetCertificateChain(0, leaf, 0, extra_store, 0, 0, 0, &ch);
    wssl x = {sizeof x, 2, checks, W(host)}; wppara p = {sizeof p, 0, &x}; wpstatus st = {sizeof st, 0xdead, 0, 0, 0};
    int r = w_crypt32_CertVerifyCertificateChainPolicy((const char *)4, ch, &p, &st);
    w_crypt32_CertFreeCertificateChain(ch); return r ? st.error : 0xffffffffu;
}
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: cert_test <self-signed server cert for daisy.test, DER>\n"); return 2; }
    void *root = w_crypt32_CertOpenSystemStoreW(0, W("ROOT"));
    int n = 0, der = 0; wctx *anchor = 0;
    for (wctx *c = w_crypt32_CertEnumCertificatesInStore(root, 0); c; c = w_crypt32_CertEnumCertificatesInStore(root, c)) {
        n++; der += c->cb > 64 && c->pb[0] == 0x30;
        if (!anchor) { void *dup = 0; w_crypt32_CertAddEncodedCertificateToStore(0, 1, c->pb, c->cb, 4, &dup); anchor = dup; }
    }
    arm("the ROOT store enumerates the Mac's trusted roots, each one encoded DER", n > 50 && der == n, "%ld roots, %ld DER", n, der);
    wchain *ch = 0; w_crypt32_CertGetCertificateChain(0, anchor, 0, 0, 0, 0, 0, &ch);
    wppara p = {sizeof p, 0, 0}; wpstatus st = {sizeof st, 0xdead, 0, 0, 0};
    w_crypt32_CertVerifyCertificateChainPolicy((const char *)1, ch, &p, &st);
    arm("a trusted root as the leaf: no chain error bits, the BASE policy passes", ch && ch->t.err == 0 && st.error == 0, "chain bits %#lx, policy %#lx", ch ? (long)ch->t.err : -1, (long)st.error);
    w_crypt32_CertFreeCertificateChain(ch);
    uint32_t cb; uint8_t *pb = slurp(argv[1], &cb); if (!pb) { fprintf(stderr, "cannot read %s\n", argv[1]); return 2; }
    void *mem = w_crypt32_CertOpenStore((const char *)2, 0, 0, 0, 0); void *leaf = 0;
    int added = w_crypt32_CertAddEncodedCertificateToStore(mem, 1, pb, cb, 1, &leaf);
    uint32_t e1 = ssl(leaf, mem, "daisy.test", 0);
    arm("negative: a self-signed server certificate is an untrusted root under the SSL policy", added && e1 == 0x800b0109u, "added %ld, policy %#lx", added, (long)e1);
    uint32_t e2 = ssl(leaf, mem, "daisy.test", 0x100);
    arm("with unknown roots allowed it passes for its own name", e2 == 0, "policy %#lx", (long)e2, 0);
    uint32_t e3 = ssl(leaf, mem, "other.test", 0x100);
    arm("... and still fails for another name (the name is checked after the root is accepted)", e3 == 0x800b010fu, "policy %#lx", (long)e3, 0);
    uint8_t h[20]; uint32_t hn = sizeof h; w_crypt32_CertGetCertificateContextProperty(leaf, 3, h, &hn);
    struct { uint32_t cb; const uint8_t *pb; } blob = {20, h};
    wctx *f = w_crypt32_CertFindCertificateInStore(mem, 1, 0, 1 << 16, &blob, 0);
    arm("the certificate is found again by its SHA-1, a Windows x64 CERT_CONTEXT", f == leaf && f->cb == cb && !memcmp(f->pb, pb, cb) && f->store == mem, "found %ld, size %ld", f == leaf, f ? (long)f->cb : 0);
    w_crypt32_CertFreeCertificateContext(f); w_crypt32_CertFreeCertificateContext(leaf); w_crypt32_CertFreeCertificateContext(anchor);
    w_crypt32_CertCloseStore(mem, 0); w_crypt32_CertCloseStore(root, 0);
    printf("%d failed\n", failed); return failed != 0; }
