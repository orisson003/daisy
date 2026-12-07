/* Handles, waitable objects, strings and path mapping shared by the native Windows functions. */
#include "pe2.h"
#include <TargetConditionals.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#if TARGET_OS_IOS || defined(PE2_CASE_INSENSITIVE_PATHS)
#include <dirent.h>
#include <sys/stat.h>
#endif

typedef struct { int type; void *obj; } hslot;
static hslot g_h[65536]; static uint32_t g_hnext = 1;
static pthread_mutex_t g_hl = PTHREAD_MUTEX_INITIALIZER;

/* handle values are 4*index + 0x1000 so they never look like pseudo handles (-1, -2) or small ints */
uint32_t h_new(int type, void *obj) {
    pthread_mutex_lock(&g_hl);
    uint32_t i = 0;
    for (uint32_t k = 0; k < 65535; k++) { uint32_t c = (g_hnext + k) % 65536; if (c && !g_h[c].type) { i = c; break; } }
    if (i) { g_h[i].type = type; g_h[i].obj = obj; g_hnext = i + 1; }
    pthread_mutex_unlock(&g_hl);
    return i ? 0x1000 + 4 * i : 0;
}
static hslot *slot(uint32_t h) { if (h < 0x1000 || (h - 0x1000) % 4) return 0; uint32_t i = (h - 0x1000) / 4; return i < 65536 && g_h[i].type ? &g_h[i] : 0; }
void *h_get(uint32_t h, int type) { hslot *s = slot(h); return s && (!type || s->type == type) ? s->obj : 0; }
int h_type(uint32_t h) { hslot *s = slot(h); return s ? s->type : 0; }
int h_close(uint32_t h) { hslot *s = slot(h); if (!s) return 0; s->type = 0; s->obj = 0; return 1; }

/* ---- strings ---- */
uint32_t wlen(const uint16_t *w) { uint32_t n = 0; while (w[n]) n++; return n; }
char *w2u(const uint16_t *w) {
    if (!w) return 0;
    uint32_t n = wlen(w); char *o = malloc(n * 3 + 1), *p = o;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = w[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < n) { c = 0x10000 + ((c - 0xd800) << 10) + (w[++i] - 0xdc00); }
        if (c < 0x80) *p++ = c;
        else if (c < 0x800) { *p++ = 0xc0 | c >> 6; *p++ = 0x80 | (c & 63); }
        else if (c < 0x10000) { *p++ = 0xe0 | c >> 12; *p++ = 0x80 | (c >> 6 & 63); *p++ = 0x80 | (c & 63); }
        else { o = realloc(o, n * 4 + 8); *p++ = 0xf0 | c >> 18; *p++ = 0x80 | (c >> 12 & 63); *p++ = 0x80 | (c >> 6 & 63); *p++ = 0x80 | (c & 63); }
    }
    *p = 0; return o;
}
uint32_t u2w(const char *s, uint16_t *out, uint32_t cap) {
    uint32_t n = 0; const uint8_t *p = (const uint8_t *)s;
    while (*p && n + 1 < cap) {
        uint32_t c = *p++;
        if (c >= 0xf0 && p[0] && p[1] && p[2]) { c = (c & 7) << 18 | (p[0] & 63) << 12 | (p[1] & 63) << 6 | (p[2] & 63); p += 3; }
        else if (c >= 0xe0 && p[0] && p[1]) { c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; }
        else if (c >= 0xc0 && p[0]) { c = (c & 31) << 6 | (p[0] & 63); p += 1; }
        if (c >= 0x10000) { if (n + 2 >= cap) break; c -= 0x10000; out[n++] = 0xd800 + (c >> 10); out[n++] = 0xdc00 + (c & 1023); }
        else out[n++] = c;
    }
    if (cap) out[n] = 0;
    return n;
}

/* ---- paths: drive C: is pe2_root on the host; '\' becomes '/'; relative paths stay relative to the cwd ---- */
static char *win2host_raw(const char *w) {
    char *o = malloc(strlen(w) + strlen(pe2_root) + 16), *p = o;
    if (!strncmp(w, "\\\\?\\", 4)) w += 4;
    if (isalpha((unsigned char)w[0]) && w[1] == ':') {
        if (tolower((unsigned char)w[0]) == 'c') p += sprintf(p, "%s", pe2_root);
        else p += sprintf(p, "%s/drive_%c", pe2_root, tolower((unsigned char)w[0]));
        w += 2;
        if (*w != '\\' && *w != '/') *p++ = '/';
    } else if (w[0] == '\\' || (w[0] == '/' && strncmp(w, pe2_root, strlen(pe2_root)))) {
        p += sprintf(p, "%s", pe2_root);
    }
    for (; *w; w++) *p++ = *w == '\\' ? '/' : *w;
    *p = 0;
    /* collapse "//" so "C:\" + "\x" does not matter */
    for (char *q = o; *q; q++) while (q[0] == '/' && q[1] == '/') memmove(q, q + 1, strlen(q));
    return o;
}

#if TARGET_OS_IOS || defined(PE2_CASE_INSENSITIVE_PATHS)
/* iOS APFS is case-sensitive: cache directory listings keyed by stat identity and resolve Windows path spellings. */
typedef struct {
    struct stat id;
    char **names;
    size_t count;
    int valid;
} pe2_dircache_t;

static pe2_dircache_t g_dircache[32];
static unsigned g_dirnext;
static pthread_mutex_t g_dirlock = PTHREAD_MUTEX_INITIALIZER;

static int same_dir(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
           a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec &&
           a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec &&
           a->st_ctimespec.tv_sec == b->st_ctimespec.tv_sec &&
           a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
}

static int apply_spelling(const char *entry, char *name, size_t len) {
    if (strlen(entry) != len || strncasecmp(entry, name, len) != 0) return 0;
    memcpy(name, entry, len);
    return 1;
}

static int scan_dir_locked(const char *path, const struct stat *id, char *name, size_t len) {
    DIR *dir = opendir(path);
    if (!dir) return 0;
    char **names = NULL;
    size_t count = 0, cap = 0;
    int found = 0, cacheable = 1;
    struct dirent *ent;
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (!ent) { if (errno) cacheable = 0; break; }
        if (!found) found = apply_spelling(ent->d_name, name, len);
        if (!cacheable) { if (found) break; continue; }
        if (count == cap) {
            size_t next = cap ? cap * 2 : 32;
            char **grown = next <= 2048 ? realloc(names, next * sizeof(*names)) : NULL;
            if (!grown) { cacheable = 0; continue; }
            names = grown; cap = next;
        }
        char *copy = strdup(ent->d_name);
        if (copy) names[count++] = copy; else cacheable = 0;
    }
    closedir(dir);
    if (cacheable) {
        pe2_dircache_t *s = &g_dircache[g_dirnext++ % (sizeof(g_dircache) / sizeof(*g_dircache))];
        for (size_t i = 0; i < s->count; i++) free(s->names[i]);
        free(s->names);
        *s = (pe2_dircache_t){.id = *id, .names = names, .count = count, .valid = 1};
    } else {
        for (size_t i = 0; i < count; i++) free(names[i]);
        free(names);
    }
    return found;
}

static int resolve_component(const char *dir, char *name, size_t len) {
    struct stat id;
    if (stat(dir, &id) != 0 || !S_ISDIR(id.st_mode)) return 0;
    pthread_mutex_lock(&g_dirlock);
    for (size_t i = 0; i < sizeof(g_dircache) / sizeof(*g_dircache); i++) {
        pe2_dircache_t *s = &g_dircache[i];
        if (!s->valid || !same_dir(&s->id, &id)) continue;
        int found = 0;
        for (size_t j = 0; j < s->count && !found; j++) found = apply_spelling(s->names[j], name, len);
        pthread_mutex_unlock(&g_dirlock);
        return found;
    }
    int found = scan_dir_locked(dir, &id, name, len);
    pthread_mutex_unlock(&g_dirlock);
    return found;
}

char *win2host(const char *w) {
    char *path = win2host_raw(w);
    struct stat st;
    if (!path || stat(path, &st) == 0) return path;
    size_t root_len = strlen(pe2_root);
    int abs = path[0] == '/';
    if (abs && (strncmp(path, pe2_root, root_len) != 0 || path[root_len] != '/')) return path;
    char *part = abs ? path + root_len + 1 : path;
    while (*part) {
        char *end = strchr(part, '/');
        if (!end) end = part + strlen(part);
        size_t len = (size_t)(end - part);
        if (!len) break;
        char sep = *end;
        *end = 0;
        int found = stat(path, &st) == 0;
        *end = sep;
        if (!found) {
            if (part == path) {
                found = resolve_component(".", part, len);
            } else {
                part[-1] = 0;
                found = resolve_component(path, part, len);
                part[-1] = '/';
            }
        }
        if (!found || !sep) break;
        part = end + 1;
    }
    return path;
}
#else
char *win2host(const char *w) { return win2host_raw(w); }
#endif

void host_errno_to_win(void) {
    uint32_t e;
    switch (errno) {
    case ENOENT: e = 2; break; case ENOTDIR: e = 3; break; case EACCES: case EPERM: e = 5; break;
    case EEXIST: e = 80; break; case ENOSPC: e = 112; break; case EBADF: e = 6; break; case ENOTEMPTY: e = 145; break;
    default: e = 31;
    }
    set_last_error(e);
}
