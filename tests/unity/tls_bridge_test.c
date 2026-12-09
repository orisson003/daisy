/* The bridge's unitytls table (TLS_C in tools/unity_gen.py) between a fake engine with the Windows convention and
   callers with the Mac one, as Mono.Unity's provider calls it. x86_64 only (the engine side is real ms_abi code);
   tls_bridge_test.sh builds it and runs it (under Rosetta on an arm64 Mac). Arms:
     errorstate_create's 16-byte result comes back whole
     create_client hands the engine the protocol range, the name, and callbacks it can call: the provider's write
       callback receives the engine's bytes with the provider's own user data
     tlsctx_read reaches the provider's read callback through the engine
     a context's x509verify callback, set after creation, answers the engine's handshake
     x509verify_explicit_ca's seven arguments arrive and its callback's answer comes back
     the record of a context is gone after tlsctx_free
     negative: the engine's table called directly with the Mac convention gets a wrong answer (what the runtime did
       with the table unwrapped) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#define WINAPI64 __attribute__((ms_abi))
#define W64_LIFTED 0
void w64_thread_attach(void) {}
#include "tls_c.inc"
#define MS __attribute__((ms_abi))
static tls_cbs e_cbs; static const void *e_vcb; static void *e_vud; static char e_cn[64]; static uint64_t e_range;
MS static tls_err e0(void) { tls_err r = {0x5ea1, 7, 0x123456789abcull}; return r; }
MS static uint64_t e8(uint64_t list, uint64_t idx, void *err) { return list * 1000 + idx; }
MS static uint64_t e17(uint64_t range, tls_cbs cbs, const char *cn, uint64_t cnl, void *err) {
    e_range = range; e_cbs = cbs; memcpy(e_cn, cn, cnl < 63 ? cnl : 63);
    ((MS uint64_t (*)(void *, const uint8_t *, uint64_t, void *))cbs.write)(cbs.data, (const uint8_t *)"hello", 5, err);
    return 0xc7c7; }
MS static void e21(uint64_t ctx, const void *cb, void *ud, void *err) { e_vcb = cb; e_vud = ud; }
MS static uint32_t e25(uint64_t ctx, void *err) { return ((MS uint32_t (*)(void *, uint64_t, void *))e_vcb)(e_vud, 0x77, err); }
MS static uint64_t e26(uint64_t ctx, uint8_t *b, uint64_t n, void *err) { return ((MS uint64_t (*)(void *, uint8_t *, uint64_t, void *))e_cbs.read)(e_cbs.data, b, n, err); }
MS static uint32_t e15(uint64_t chain, uint64_t ca, const char *cn, uint64_t cnl, const void *cb, void *ud, void *err) {
    return cnl == 4 && !memcmp(cn, "host", 4) ? ((MS uint32_t (*)(void *, uint64_t, uint32_t, void *))cb)(ud, chain + ca, 3, err) : 0xbad; }
MS static void e29(uint64_t ctx) {}
/* the provider's side: Mac functions */
static void *m_wud; static char m_wbuf[16];
static uint64_t m_write(void *ud, const uint8_t *d, uint64_t n, void *err) { m_wud = ud; memcpy(m_wbuf, d, n < 15 ? n : 15); return n; }
static uint64_t m_read(void *ud, uint8_t *b, uint64_t n, void *err) { if (ud != (void *)0x6c) return 0; memcpy(b, "abc", 3); return 3; }
static uint32_t m_verify(void *ud, uint64_t chain, void *err) { return ud == (void *)0x99 && chain == 0x77 ? 0x8 : 0xdead; }
static uint32_t m_x509(void *ud, uint64_t cert, uint32_t result, void *err) { return ud == (void *)0x55 ? (uint32_t)cert + result : 0xdead; }
static int failed;
static void arm(const char *n, int ok, long got) { printf("%s %s (got %#lx)\n", ok ? "ok  " : "FAIL", n, got); failed += !ok; }
int main(void) {
    static tls_iface eng; eng.invalid = 0; eng.range_default = 2ull << 32;
    eng.fn[0] = (const void *)e0; eng.fn[8] = (const void *)e8; eng.fn[15] = (const void *)e15; eng.fn[17] = (const void *)e17;
    eng.fn[21] = (const void *)e21; eng.fn[25] = (const void *)e25; eng.fn[26] = (const void *)e26; eng.fn[29] = (const void *)e29;
    const tls_iface *t = tls_wrap(&eng);
    tls_err es = ((tls_err (*)(void))t->fn[0])();
    arm("errorstate_create's 16-byte result comes back whole", es.magic == 0x5ea1 && es.code == 7 && es.reserved == 0x123456789abcull, (long)es.reserved);
    tls_cbs cbs = {(const void *)m_read, (const void *)m_write, (void *)0x6c};
    uint64_t ctx = ((uint64_t (*)(uint64_t, tls_cbs, const char *, uint64_t, void *))t->fn[17])(1ull | 2ull << 32, cbs, "daisy.test", 10, &es);
    arm("create_client: range, name and a write callback the engine can call, with the provider's user data",
        ctx == 0xc7c7 && e_range == (1ull | 2ull << 32) && !strcmp(e_cn, "daisy.test") && m_wud == (void *)0x6c && !strcmp(m_wbuf, "hello"), (long)ctx);
    uint8_t b[8] = {0}; uint64_t n = ((uint64_t (*)(uint64_t, uint8_t *, uint64_t, void *))t->fn[26])(ctx, b, 8, &es);
    arm("tlsctx_read reaches the provider's read callback through the engine", n == 3 && !memcmp(b, "abc", 3), (long)n);
    ((void (*)(uint64_t, const void *, void *, void *))t->fn[21])(ctx, (const void *)m_verify, (void *)0x99, &es);
    uint32_t v = ((uint32_t (*)(uint64_t, void *))t->fn[25])(ctx, &es);
    arm("a context's x509verify callback, set after creation, answers the engine's handshake", v == 0x8, v);
    uint32_t x = ((uint32_t (*)(uint64_t, uint64_t, const char *, uint64_t, const void *, void *, void *))t->fn[15])(0x100, 0x20, "host", 4, (const void *)m_x509, (void *)0x55, &es);
    arm("x509verify_explicit_ca: seven arguments arrive, its callback's answer comes back", x == 0x123, x);
    ((void (*)(uint64_t))t->fn[29])(ctx);
    arm("the context's record is gone after tlsctx_free", !tls_find(ctx) && !g_tls_recs, (long)(uintptr_t)tls_find(ctx));
    uint64_t good = ((uint64_t (*)(uint64_t, uint64_t, void *))t->fn[8])(5, 3, 0);
    uint64_t raw = ((uint64_t (*)(uint64_t, uint64_t, void *))eng.fn[8])(5, 3, 0);
    arm("negative: the engine's own table called with the Mac convention answers wrong (the wrapped one: 5003)", good == 5003 && raw != 5003, (long)raw);
    printf("%d failed\n", failed); return failed != 0; }
