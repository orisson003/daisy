/* advapi32 registry: a real, persistent registry for one program.

   Windows programs keep their settings here (Unity's PlayerPrefs, most games' options, an app's recent files): a
   registry that only answered "missing" and refused every write threw their settings away, and some stopped on it
   (Unity: "Could not store preference value"). Keys and values live in memory and in one text file in the program's
   own folder (C:\daisy\.daisy-registry), written whole and atomically after every change. The Steam values the Steam
   bridge answers (steam64.m) still come first for Software\Valve\Steam.

   Roots: HKEY_CLASSES_ROOT, HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE, HKEY_USERS, HKEY_CURRENT_CONFIG, given as the
   predefined handle values (sign-extended on 64-bit Windows). Names compare case-insensitively (ASCII), keep the case
   they were made with, and are kept in UTF-8; string data is kept as Windows keeps it, UTF-16, and the A functions
   convert (DAISY's A functions read and write UTF-8). Types are stored, never checked against the data, as Windows
   does. Error codes are Windows': 2 not found, 5 access denied, 6 bad handle, 87 bad parameter, 234 more data,
   259 no more items, 1630 type not allowed by RegGetValue's flags. */
#ifndef DAISY_W32
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "w64.h"

int w64_hpath(const char *w, char *o, int n);
/* the Steam bridge answers Software\Valve\Steam when the program has it (weak "missing" otherwise) */
__attribute__((weak)) int w64_steam_regkey(const char *k) { return 0; }
__attribute__((weak)) int w64_steam_regval(int key, const char *name, uint32_t *type, uint8_t *buf, uint32_t *len) { return 2; }
#define ST_KEY0 0x5700   /* Steam's handles: ST_KEY0 + 1 = Software\Valve\Steam, + 2 = its ActiveProcess */
#define RK0 0x5900        /* this registry's open-key handles: RK0 + slot */
#define NSLOT 4096

typedef struct { char *name; uint32_t type, len; uint8_t *data; } rval;
typedef struct { char *path; rval *v; int nv; } rkey;   /* path: "HKCU\Software\Kuppi" */
static rkey *g_k; static int g_nk, g_loaded;
static char *g_slot[NSLOT];
static pthread_mutex_t g_m = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;

static const char *root_name(uint64_t h) {
    uint32_t l = (uint32_t)h; if ((h >> 32) && (h >> 32) != 0xffffffffu) return 0;
    switch (l) { case 0x80000000: return "HKCR"; case 0x80000001: return "HKCU"; case 0x80000002: return "HKLM";
                 case 0x80000003: return "HKU"; case 0x80000005: return "HKCC"; } return 0; }

/* ---- UTF-8 <-> UTF-16 (BMP and surrogate pairs) */
static size_t u16len(const uint16_t *s) { size_t n = 0; while (s && s[n]) n++; return n; }
static char *u8of(const uint16_t *s, size_t n) {   /* n units, not counting a terminator */
    char *o = malloc(n * 3 + 1), *p = o;
    for (size_t i = 0; i < n; i++) { uint32_t c = s[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (s[++i] - 0xdc00); }
        if (c < 0x80) *p++ = (char)c; else if (c < 0x800) { *p++ = (char)(0xc0 | c >> 6); *p++ = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { *p++ = (char)(0xe0 | c >> 12); *p++ = (char)(0x80 | (c >> 6 & 63)); *p++ = (char)(0x80 | (c & 63)); }
        else { *p++ = (char)(0xf0 | c >> 18); *p++ = (char)(0x80 | (c >> 12 & 63)); *p++ = (char)(0x80 | (c >> 6 & 63)); *p++ = (char)(0x80 | (c & 63)); } }
    *p = 0; return o; }
static uint16_t *u16of(const char *s, size_t n, size_t *out) {   /* n bytes */
    uint16_t *o = malloc((n + 1) * 2); size_t k = 0;
    for (size_t i = 0; i < n;) { uint32_t c = (uint8_t)s[i++];
        if (c >= 0xf0 && i + 2 < n) { c = (c & 7) << 18 | ((uint8_t)s[i] & 63) << 12 | ((uint8_t)s[i + 1] & 63) << 6 | ((uint8_t)s[i + 2] & 63); i += 3; }
        else if (c >= 0xe0 && i + 1 < n) { c = (c & 15) << 12 | ((uint8_t)s[i] & 63) << 6 | ((uint8_t)s[i + 1] & 63); i += 2; }
        else if (c >= 0xc0 && i < n) { c = (c & 31) << 6 | ((uint8_t)s[i] & 63); i += 1; }
        if (c >= 0x10000) { c -= 0x10000; o[k++] = (uint16_t)(0xd800 + (c >> 10)); o[k++] = (uint16_t)(0xdc00 + (c & 1023)); } else o[k++] = (uint16_t)c; }
    o[k] = 0; if (out) *out = k; return o; }
static char *wname(const uint16_t *w) { return w ? u8of(w, u16len(w)) : 0; }
static int isstr(uint32_t t) { return t == 1 || t == 2 || t == 7; }   /* REG_SZ, REG_EXPAND_SZ, REG_MULTI_SZ */

/* ---- the store */
static void store_path(char *o, int n) { if (!w64_hpath("C:\\daisy\\.daisy-registry", o, n)) snprintf(o, n, ".daisy-registry"); }
static rkey *find(const char *p) { for (int i = 0; i < g_nk; i++) if (!strcasecmp(g_k[i].path, p)) return &g_k[i]; return 0; }
static rkey *make(const char *p) {
    rkey *k = find(p); if (k) return k;
    const char *b = strrchr(p, '\\'); if (b) { char *par = strndup(p, (size_t)(b - p)); make(par); free(par); }   /* ancestors exist too */
    g_k = realloc(g_k, sizeof *g_k * (size_t)(g_nk + 1)); k = &g_k[g_nk++]; memset(k, 0, sizeof *k); k->path = strdup(p); return k; }
static rval *vfind(rkey *k, const char *n) { for (int i = 0; i < k->nv; i++) if (!strcasecmp(k->v[i].name, n ? n : "")) return &k->v[i]; return 0; }
static void esc(FILE *f, const char *s) { for (; *s; s++) { if (*s == '%' || *s == '\t' || *s == '\n' || *s == '\r') fprintf(f, "%%%02x", (uint8_t)*s); else fputc(*s, f); } }
static void unesc(char *s) { char *o = s; for (; *s; s++) { if (*s == '%' && s[1] && s[2]) { unsigned v; sscanf(s + 1, "%2x", &v); *o++ = (char)v; s += 2; } else *o++ = *s; } *o = 0; }
static void save(void) {
    char p[1024], t[1100]; store_path(p, sizeof p); snprintf(t, sizeof t, "%s.tmp", p);
    FILE *f = fopen(t, "w"); if (!f) { fprintf(stderr, "w64: the registry could not be saved to %s\n", p); return; }
    fputs("DAISY registry 1\n", f);
    for (int i = 0; i < g_nk; i++) {
        fputs("K\t", f); esc(f, g_k[i].path); fputc('\n', f);
        for (int j = 0; j < g_k[i].nv; j++) { rval *v = &g_k[i].v[j];
            fputs("V\t", f); esc(f, v->name); fprintf(f, "\t%u\t", v->type); for (uint32_t b = 0; b < v->len; b++) fprintf(f, "%02x", v->data[b]); fputc('\n', f); } }
    if (fclose(f) || rename(t, p)) { fprintf(stderr, "w64: the registry could not be saved to %s\n", p); unlink(t); } }
static void load(void) {
    if (g_loaded) return; g_loaded = 1;
    char p[1024]; store_path(p, sizeof p); FILE *f = fopen(p, "r"); if (!f) return;
    char *ln = 0; size_t cap = 0; ssize_t n; rkey *cur = 0;
    while ((n = getline(&ln, &cap, f)) > 0) {
        if (ln[n - 1] == '\n') ln[--n] = 0;
        if (!strncmp(ln, "K\t", 2)) { unesc(ln + 2); cur = make(ln + 2); continue; }
        if (strncmp(ln, "V\t", 2) || !cur) continue;
        char *nm = ln + 2, *ty = strchr(nm, '\t'); if (!ty) continue; *ty++ = 0; char *hx = strchr(ty, '\t'); if (!hx) continue; *hx++ = 0;
        unesc(nm); size_t hl = strlen(hx) / 2; uint8_t *d = malloc(hl ? hl : 1); for (size_t i = 0; i < hl; i++) { unsigned v; sscanf(hx + 2 * i, "%2x", &v); d[i] = (uint8_t)v; }
        cur->v = realloc(cur->v, sizeof *cur->v * (size_t)(cur->nv + 1)); cur->v[cur->nv++] = (rval){strdup(nm), (uint32_t)strtoul(ty, 0, 10), (uint32_t)hl, d}; }
    free(ln); fclose(f); }

/* ---- handles: a key handle names a path; a root names itself */
static int keypath(uint64_t h, char *o, int n) {   /* 0 when the handle is not this registry's */
    const char *r = root_name(h); if (r) { snprintf(o, n, "%s", r); return 1; }
    if (h >= RK0 && h < RK0 + NSLOT && g_slot[h - RK0]) { snprintf(o, n, "%s", g_slot[h - RK0]); return 1; }
    return 0; }
static void join(char *o, int n, const char *base, const char *sub) {   /* sub may be NULL, empty, or have leading/trailing '\' */
    if (!sub) sub = ""; while (*sub == '\\') sub++;
    snprintf(o, n, "%s%s%s", base, *sub ? "\\" : "", sub); size_t l = strlen(o); while (l && o[l - 1] == '\\') o[--l] = 0; }
static uint64_t slot(const char *p) { for (int i = 0; i < NSLOT; i++) if (!g_slot[i]) { g_slot[i] = strdup(p); return RK0 + (uint64_t)i; } return 0; }
static int steam_open(uint64_t base, const char *sub, uint64_t *out) {
    char p[600]; if (base == ST_KEY0 + 1) snprintf(p, sizeof p, "software\\valve\\steam\\%s", sub ? sub : ""); else snprintf(p, sizeof p, "%s", sub ? sub : "");
    size_t n = strlen(p); while (n && p[n - 1] == '\\') p[--n] = 0;
    int r = (base == ST_KEY0 + 1 && (!sub || !*sub)) ? 1 : w64_steam_regkey(p);
    if (!r) return 2; *out = ST_KEY0 + (uint64_t)r; return 0; }

static int reg_open(uint64_t base, const char *sub, int create, uint64_t *out, uint32_t *disp) {
    if (!out) return 87; *out = 0;
    pthread_mutex_lock(&g_m); load();
    char b[600], p[1200]; int r;
    if (!keypath(base, b, sizeof b)) { pthread_mutex_unlock(&g_m); return base > ST_KEY0 && base < ST_KEY0 + 0x100 ? steam_open(base, sub, out) : 6; }
    join(p, sizeof p, b, sub);
    rkey *k = find(p);
    if (!k && !create && !strchr(p, '\\')) k = make(p);   /* a root always exists */
    if (!k && !create) { pthread_mutex_unlock(&g_m); r = steam_open(base, sub, out); return r; }
    if (disp) *disp = k ? 2 : 1;   /* REG_OPENED_EXISTING_KEY, REG_CREATED_NEW_KEY */
    if (!k) { k = make(p); save(); }
    *out = slot(k->path); r = *out ? 0 : 1450;   /* ERROR_NO_SYSTEM_RESOURCES */
    pthread_mutex_unlock(&g_m); return r; }

static rkey *key_of(uint64_t h) { char p[600]; if (!keypath(h, p, sizeof p)) return 0; load(); rkey *k = find(p); return k ? k : !strchr(p, '\\') ? make(p) : 0; }

/* set: data as given (W form); A form converts string data to UTF-16 first */
static int reg_set(uint64_t h, const char *name, uint32_t type, const uint8_t *d, uint32_t len) {
    pthread_mutex_lock(&g_m); rkey *k = key_of(h); if (!k) { pthread_mutex_unlock(&g_m); return 6; }
    rval *v = vfind(k, name);
    if (!v) { k->v = realloc(k->v, sizeof *k->v * (size_t)(k->nv + 1)); v = &k->v[k->nv++]; v->name = strdup(name ? name : ""); v->data = 0; }
    free(v->data); v->type = type; v->len = len; v->data = malloc(len ? len : 1); if (len && d) memcpy(v->data, d, len); else if (len) memset(v->data, 0, len);
    save(); pthread_mutex_unlock(&g_m); return 0; }

/* query into a W-shaped buffer, or (a) an A-shaped one: string data back to UTF-8 */
static int reg_query(uint64_t h, const char *name, uint32_t *type, uint8_t *d, uint32_t *cb, int a) {
    if (h > ST_KEY0 && h < ST_KEY0 + 0x100) {   /* Steam's keys: the bridge's values, REG_SZ in UTF-8 (the A form) */
        uint8_t v[600]; uint32_t ty = 0, len = sizeof v; int e = w64_steam_regval((int)(h - ST_KEY0), name, &ty, v, &len); if (e) return e;
        uint32_t need = (!a && ty == 1) ? 2 * len : len;
        if (type) *type = ty; if (!cb) return 0; if (d && *cb < need) { *cb = need; return 234; }
        if (d) { if (!a && ty == 1) for (uint32_t j = 0; j < len; j++) ((uint16_t *)d)[j] = v[j]; else memcpy(d, v, len); }
        *cb = need; return 0; }
    pthread_mutex_lock(&g_m); rkey *k = key_of(h); if (!k) { pthread_mutex_unlock(&g_m); return 6; }
    rval *v = vfind(k, name); if (!v) { pthread_mutex_unlock(&g_m); return 2; }
    uint8_t *src = v->data; uint32_t need = v->len; char *conv = 0;
    if (a && isstr(v->type)) { conv = u8of((const uint16_t *)v->data, v->len / 2); need = (uint32_t)strlen(conv) + 1;
        if (v->type == 7) {   /* MULTI_SZ: each string converted, the NULs between them kept */
            size_t u = v->len / 2; free(conv); conv = malloc(u * 3 + 2); char *q = conv; const uint16_t *w = (const uint16_t *)v->data;
            for (size_t i = 0; i < u;) { size_t e = i; while (e < u && w[e]) e++; char *s = u8of(w + i, e - i); size_t sl = strlen(s); memcpy(q, s, sl + 1); q += sl + 1; free(s); i = e + 1; }
            need = (uint32_t)(q - conv); }
        src = (uint8_t *)conv; }
    if (type) *type = v->type;
    int r = 0;
    if (cb) { if (d && *cb < need) r = 234; else if (d) memcpy(d, src, need); *cb = need; }
    free(conv); pthread_mutex_unlock(&g_m); return r; }

static int reg_delval(uint64_t h, const char *name) {
    pthread_mutex_lock(&g_m); rkey *k = key_of(h); if (!k) { pthread_mutex_unlock(&g_m); return 6; }
    for (int i = 0; i < k->nv; i++) if (!strcasecmp(k->v[i].name, name ? name : "")) {
        free(k->v[i].name); free(k->v[i].data); k->v[i] = k->v[--k->nv]; save(); pthread_mutex_unlock(&g_m); return 0; }
    pthread_mutex_unlock(&g_m); return 2; }

static int under(const char *p, const char *base) { size_t n = strlen(base); return !strncasecmp(p, base, n) && p[n] == '\\'; }
static void drop(int i) { for (int j = 0; j < g_k[i].nv; j++) { free(g_k[i].v[j].name); free(g_k[i].v[j].data); } free(g_k[i].v); free(g_k[i].path); g_k[i] = g_k[--g_nk]; }
/* tree: 0 = the key only (fails with subkeys), 1 = the key and everything below it, 2 = what is below and the key's
   values, the key itself kept (RegDeleteTree) */
static int reg_delkey(uint64_t h, const char *sub, int tree) {
    pthread_mutex_lock(&g_m); load(); char b[600], p[1200];
    if (!keypath(h, b, sizeof b)) { pthread_mutex_unlock(&g_m); return 6; }
    join(p, sizeof p, b, sub); if (!strchr(p, '\\') && tree != 2) { pthread_mutex_unlock(&g_m); return 5; }   /* a root stays */
    if (!find(p)) { pthread_mutex_unlock(&g_m); return 2; }
    int kids = 0; for (int i = 0; i < g_nk; i++) kids += under(g_k[i].path, p);
    if (kids && tree == 0) { pthread_mutex_unlock(&g_m); return 5; }
    for (int i = g_nk - 1; i >= 0; i--) if (under(g_k[i].path, p) || (tree != 2 && !strcasecmp(g_k[i].path, p))) drop(i);
    if (tree == 2) { rkey *k = find(p); if (k) { for (int j = 0; j < k->nv; j++) { free(k->v[j].name); free(k->v[j].data); } k->nv = 0; } }
    save(); pthread_mutex_unlock(&g_m); return 0; }

/* the immediate subkeys of a key, in the order they were made */
static int subkeys(const char *p, const char **names, int max) {
    int n = 0; size_t pl = strlen(p);
    for (int i = 0; i < g_nk && n < max; i++) if (under(g_k[i].path, p) && !strchr(g_k[i].path + pl + 1, '\\')) names[n++] = g_k[i].path + pl + 1;
    return n; }

/* ---------------------------------------------------------------- the API */
#define H(k) ((uint64_t)(uintptr_t)(k))
W64(advapi32, RegOpenKeyExW, int, void *k, const uint16_t *s, uint32_t o, uint32_t a, void **h) { char *u = wname(s); uint64_t r; int e = reg_open(H(k), u, 0, &r, 0); free(u); if (h) *h = (void *)(uintptr_t)r; return e; }
W64(advapi32, RegOpenKeyExA, int, void *k, const char *s, uint32_t o, uint32_t a, void **h) { uint64_t r; int e = reg_open(H(k), s, 0, &r, 0); if (h) *h = (void *)(uintptr_t)r; return e; }
W64(advapi32, RegOpenKeyW, int, void *k, const uint16_t *s, void **h) { return w_advapi32_RegOpenKeyExW(k, s, 0, 0, h); }
W64(advapi32, RegOpenKeyA, int, void *k, const char *s, void **h) { return w_advapi32_RegOpenKeyExA(k, s, 0, 0, h); }
W64(advapi32, RegCreateKeyExW, int, void *k, const uint16_t *s, uint32_t r, void *c, uint32_t o, uint32_t sam, void *sa, void **h, uint32_t *d) {
    char *u = wname(s); uint64_t out; int e = reg_open(H(k), u, 1, &out, d); free(u); if (h) *h = (void *)(uintptr_t)out; return e; }
W64(advapi32, RegCreateKeyExA, int, void *k, const char *s, uint32_t r, char *c, uint32_t o, uint32_t sam, void *sa, void **h, uint32_t *d) {
    uint64_t out; int e = reg_open(H(k), s, 1, &out, d); if (h) *h = (void *)(uintptr_t)out; return e; }
W64(advapi32, RegCreateKeyW, int, void *k, const uint16_t *s, void **h) { return w_advapi32_RegCreateKeyExW(k, s, 0, 0, 0, 0, 0, h, 0); }
W64(advapi32, RegCreateKeyA, int, void *k, const char *s, void **h) { return w_advapi32_RegCreateKeyExA(k, s, 0, 0, 0, 0, 0, h, 0); }
W64(advapi32, RegCloseKey, int, void *k) {
    uint64_t h = H(k); if (h >= RK0 && h < RK0 + NSLOT) { pthread_mutex_lock(&g_m); free(g_slot[h - RK0]); g_slot[h - RK0] = 0; pthread_mutex_unlock(&g_m); }
    return 0; }
W64(advapi32, RegOpenCurrentUser, int, uint32_t a, uint64_t *h) { if (!h) return 87; *h = 0x80000001; return 0; }
W64(advapi32, RegFlushKey, int, void *k) { return 0; }   /* every change is already on disk */
W64(advapi32, RegNotifyChangeKeyValue, int, void *k, int sub, uint32_t f, void *ev, int async) { return 0; }   /* no other writer: nothing to report */

W64(advapi32, RegSetValueExW, int, void *k, const uint16_t *n, uint32_t r, uint32_t t, const uint8_t *d, uint32_t len) {
    char *u = wname(n); int e = reg_set(H(k), u, t, d, len); free(u); return e; }
W64(advapi32, RegSetValueExA, int, void *k, const char *n, uint32_t r, uint32_t t, const uint8_t *d, uint32_t len) {
    if (!isstr(t) || !d) return reg_set(H(k), n, t, d, len);
    size_t wl; uint16_t *w = u16of((const char *)d, len, &wl);   /* the terminator(s) given in len come along */
    int e = reg_set(H(k), n, t, (const uint8_t *)w, (uint32_t)(wl * 2)); free(w); return e; }
W64(advapi32, RegSetKeyValueW, int, void *k, const uint16_t *sub, const uint16_t *n, uint32_t t, const uint8_t *d, uint32_t len) {
    void *h; int e = w_advapi32_RegCreateKeyExW(k, sub, 0, 0, 0, 0, 0, &h, 0); if (e) return e; e = w_advapi32_RegSetValueExW(h, n, 0, t, d, len); w_advapi32_RegCloseKey(h); return e; }
/* the old forms: a key's "value" is its unnamed value, a string; n counts bytes, terminator included */
W64(advapi32, RegQueryValueW, int, void *k, const uint16_t *sub, uint16_t *o, int32_t *n) {
    char *u = wname(sub); uint64_t h = H(k); int e = 0;
    if (u && *u) { e = reg_open(H(k), u, 0, &h, 0); } free(u); if (e) return e;
    uint32_t t = 0, sz = n ? (uint32_t)*n : 0; e = reg_query(h, "", &t, (uint8_t *)o, n ? &sz : 0, 0);
    if (e == 2) { e = 0; sz = 2; if (o && n && *n >= 2) o[0] = 0; else if (o) e = 234; }   /* no value set: an empty string, as Windows answers */
    if (n) *n = (int32_t)sz; if (h != H(k)) w_advapi32_RegCloseKey((void *)(uintptr_t)h); return e; }
W64(advapi32, RegQueryValueA, int, void *k, const char *sub, char *o, int32_t *n) {
    uint64_t h = H(k); int e = 0; if (sub && *sub) e = reg_open(H(k), sub, 0, &h, 0); if (e) return e;
    uint32_t t = 0, sz = n ? (uint32_t)*n : 0; e = reg_query(h, "", &t, (uint8_t *)o, n ? &sz : 0, 1);
    if (e == 2) { e = 0; sz = 1; if (o && n && *n >= 1) o[0] = 0; else if (o) e = 234; }
    if (n) *n = (int32_t)sz; if (h != H(k)) w_advapi32_RegCloseKey((void *)(uintptr_t)h); return e; }
W64(advapi32, RegSetValueW, int, void *k, const uint16_t *sub, uint32_t t, const uint16_t *d, uint32_t n) {
    if (t != 1) return 87; char *u = wname(sub); uint64_t h; int e = reg_open(H(k), u ? u : "", 1, &h, 0); free(u); if (e) return e;
    e = reg_set(h, "", 1, (const uint8_t *)d, (uint32_t)((u16len(d) + 1) * 2)); w_advapi32_RegCloseKey((void *)(uintptr_t)h); return e; }
W64(advapi32, RegSetValueA, int, void *k, const char *sub, uint32_t t, const char *d, uint32_t n) {
    if (t != 1) return 87; uint64_t h; int e = reg_open(H(k), sub ? sub : "", 1, &h, 0); if (e) return e;
    size_t wl; uint16_t *w = u16of(d ? d : "", d ? strlen(d) : 0, &wl); e = reg_set(h, "", 1, (const uint8_t *)w, (uint32_t)((wl + 1) * 2)); free(w);
    w_advapi32_RegCloseKey((void *)(uintptr_t)h); return e; }
W64(advapi32, RegQueryValueExW, int, void *k, const uint16_t *n, void *r, uint32_t *t, uint8_t *d, uint32_t *s) {
    char *u = wname(n); int e = reg_query(H(k), u ? u : "", t, d, s, 0); free(u); return e; }
W64(advapi32, RegQueryValueExA, int, void *k, const char *n, void *r, uint32_t *t, uint8_t *d, uint32_t *s) { return reg_query(H(k), n ? n : "", t, d, s, 1); }
/* RegGetValue: the value under an optional subkey, its type limited by flags (RRF_RT_*: bit 1 << type, QWORD 0x40),
   strings always terminated */
static int typebit(uint32_t t) { return t == 11 ? 0x40 : t == 7 ? 0x20 : t <= 4 ? 1 << t : 0; }
static int getvalue(void *k, const char *sub, const char *n, uint32_t f, uint32_t *t, uint8_t *d, uint32_t *s, int a) {
    void *h = k; int e; if (sub && *sub) { uint64_t o; e = reg_open(H(k), sub, 0, &o, 0); if (e) return e; h = (void *)(uintptr_t)o; }
    uint32_t ty = 0, need = 0; e = reg_query(H(h), n ? n : "", &ty, 0, &need, a);
    if (!e && (f & 0xffff) != 0xffff && !(typebit(ty) & f)) e = 1630;
    if (!e) { if (t) *t = ty; if (s) { if (d && *s < need) { *s = need; e = 234; } else if (d) e = reg_query(H(h), n ? n : "", 0, d, s, a); else *s = need; } }
    if (h != k) w_advapi32_RegCloseKey(h); return e; }
W64(advapi32, RegGetValueW, int, void *k, const uint16_t *sub, const uint16_t *n, uint32_t f, uint32_t *t, uint8_t *d, uint32_t *s) {
    char *us = wname(sub), *un = wname(n); int e = getvalue(k, us, un, f, t, d, s, 0); free(us); free(un); return e; }
W64(advapi32, RegGetValueA, int, void *k, const char *sub, const char *n, uint32_t f, uint32_t *t, uint8_t *d, uint32_t *s) { return getvalue(k, sub, n, f, t, d, s, 1); }

W64(advapi32, RegDeleteValueW, int, void *k, const uint16_t *n) { char *u = wname(n); int e = reg_delval(H(k), u); free(u); return e; }
W64(advapi32, RegDeleteValueA, int, void *k, const char *n) { return reg_delval(H(k), n); }
W64(advapi32, RegDeleteKeyW, int, void *k, const uint16_t *s) { char *u = wname(s); int e = reg_delkey(H(k), u, 0); free(u); return e; }
W64(advapi32, RegDeleteKeyA, int, void *k, const char *s) { return reg_delkey(H(k), s, 0); }
W64(advapi32, RegDeleteKeyExW, int, void *k, const uint16_t *s, uint32_t sam, uint32_t r) { return w_advapi32_RegDeleteKeyW(k, s); }
W64(advapi32, RegDeleteKeyExA, int, void *k, const char *s, uint32_t sam, uint32_t r) { return reg_delkey(H(k), s, 0); }
W64(advapi32, RegDeleteTreeW, int, void *k, const uint16_t *s) { char *u = wname(s); int e = reg_delkey(H(k), u, s ? 1 : 2); free(u); return e; }
W64(advapi32, RegDeleteTreeA, int, void *k, const char *s) { return reg_delkey(H(k), s, s ? 1 : 2); }
W64(shlwapi, SHGetValueW, int, void *k, const uint16_t *sub, const uint16_t *v, uint32_t *t, uint8_t *d, uint32_t *s) {
    void *h = 0; int r = w_advapi32_RegOpenKeyExW(k, sub, 0, 0x20019, &h); if (r) return r;
    r = w_advapi32_RegQueryValueExW(h, v, 0, t, d, s); w_advapi32_RegCloseKey(h); return r; }
W64(shlwapi, SHGetValueA, int, void *k, const char *sub, const char *v, uint32_t *t, uint8_t *d, uint32_t *s) {
    void *h = 0; int r = w_advapi32_RegOpenKeyExA(k, sub, 0, 0x20019, &h); if (r) return r;
    r = w_advapi32_RegQueryValueExA(h, v, 0, t, d, s); w_advapi32_RegCloseKey(h); return r; }
W64(shlwapi, SHDeleteKeyW, int, void *k, const uint16_t *s) { char *u = wname(s); int e = reg_delkey(H(k), u, 1); free(u); return e; }
W64(shlwapi, SHDeleteKeyA, int, void *k, const char *s) { return reg_delkey(H(k), s, 1); }

/* enumeration: names returned in the caller's form; *n is in characters without the terminator */
static int put_name(const char *s, void *o, uint32_t *n, int a) {
    if (!n) return 87;
    if (a) { uint32_t l = (uint32_t)strlen(s); if (!o || *n <= l) { *n = l; return 234; } memcpy(o, s, l + 1); *n = l; return 0; }
    size_t wl; uint16_t *w = u16of(s, strlen(s), &wl); int r = 0;
    if (!o || *n <= wl) { *n = (uint32_t)wl; r = 234; } else { memcpy(o, w, (wl + 1) * 2); *n = (uint32_t)wl; }
    free(w); return r; }
static int enumkey(void *k, uint32_t i, void *name, uint32_t *n, int a) {
    pthread_mutex_lock(&g_m); rkey *kk = key_of(H(k)); if (!kk) { pthread_mutex_unlock(&g_m); return 6; }
    const char *nm[1024]; int c = subkeys(kk->path, nm, 1024);
    int r = (int)i >= c ? 259 : put_name(nm[i], name, n, a); pthread_mutex_unlock(&g_m); return r; }
W64(advapi32, RegEnumKeyExW, int, void *k, uint32_t i, uint16_t *name, uint32_t *n, uint32_t *r, uint16_t *cls, uint32_t *cn, uint64_t *t) {
    if (cn) *cn = 0; if (t) *t = 0; return enumkey(k, i, name, n, 0); }
W64(advapi32, RegEnumKeyExA, int, void *k, uint32_t i, char *name, uint32_t *n, uint32_t *r, char *cls, uint32_t *cn, uint64_t *t) {
    if (cn) *cn = 0; if (t) *t = 0; return enumkey(k, i, name, n, 1); }
W64(advapi32, RegEnumKeyW, int, void *k, uint32_t i, uint16_t *name, uint32_t cch) { uint32_t n = cch; return enumkey(k, i, name, &n, 0); }
W64(advapi32, RegEnumKeyA, int, void *k, uint32_t i, char *name, uint32_t cch) { uint32_t n = cch; return enumkey(k, i, name, &n, 1); }
static int enumval(void *k, uint32_t i, void *name, uint32_t *n, uint32_t *t, uint8_t *d, uint32_t *s, int a) {
    pthread_mutex_lock(&g_m); rkey *kk = key_of(H(k)); if (!kk) { pthread_mutex_unlock(&g_m); return 6; }
    if ((int)i >= kk->nv) { pthread_mutex_unlock(&g_m); return 259; }
    char *nm = strdup(kk->v[i].name); int r = put_name(nm, name, n, a);
    if (!r && (t || s)) r = reg_query(H(k), nm, t, d, s, a);
    free(nm); pthread_mutex_unlock(&g_m); return r; }
W64(advapi32, RegEnumValueW, int, void *k, uint32_t i, uint16_t *name, uint32_t *n, uint32_t *r, uint32_t *t, uint8_t *d, uint32_t *s) { return enumval(k, i, name, n, t, d, s, 0); }
W64(advapi32, RegEnumValueA, int, void *k, uint32_t i, char *name, uint32_t *n, uint32_t *r, uint32_t *t, uint8_t *d, uint32_t *s) { return enumval(k, i, name, n, t, d, s, 1); }
static int queryinfo(void *k, uint32_t *nsub, uint32_t *msub, uint32_t *mcls, uint32_t *nval, uint32_t *mvn, uint32_t *mvl, uint32_t *sd, uint64_t *t) {
    pthread_mutex_lock(&g_m); rkey *kk = key_of(H(k)); if (!kk) { pthread_mutex_unlock(&g_m); return 6; }
    const char *nm[1024]; int c = subkeys(kk->path, nm, 1024); uint32_t ms = 0, mn = 0, ml = 0;
    for (int i = 0; i < c; i++) if (strlen(nm[i]) > ms) ms = (uint32_t)strlen(nm[i]);
    for (int i = 0; i < kk->nv; i++) { if (strlen(kk->v[i].name) > mn) mn = (uint32_t)strlen(kk->v[i].name); if (kk->v[i].len > ml) ml = kk->v[i].len; }
    if (nsub) *nsub = (uint32_t)c; if (msub) *msub = ms; if (mcls) *mcls = 0; if (nval) *nval = (uint32_t)kk->nv;
    if (mvn) *mvn = mn; if (mvl) *mvl = ml; if (sd) *sd = 0; if (t) *t = 0;
    pthread_mutex_unlock(&g_m); return 0; }
W64(advapi32, RegQueryInfoKeyW, int, void *k, uint16_t *cls, uint32_t *cn, uint32_t *r, uint32_t *nsub, uint32_t *msub, uint32_t *mcls, uint32_t *nval, uint32_t *mvn, uint32_t *mvl, uint32_t *sd, uint64_t *t) {
    if (cn) { if (cls && *cn) cls[0] = 0; *cn = 0; } return queryinfo(k, nsub, msub, mcls, nval, mvn, mvl, sd, t); }
W64(advapi32, RegQueryInfoKeyA, int, void *k, char *cls, uint32_t *cn, uint32_t *r, uint32_t *nsub, uint32_t *msub, uint32_t *mcls, uint32_t *nval, uint32_t *mvn, uint32_t *mvl, uint32_t *sd, uint64_t *t) {
    if (cn) { if (cls && *cn) cls[0] = 0; *cn = 0; } return queryinfo(k, nsub, msub, mcls, nval, mvn, mvl, sd, t); }
#endif
