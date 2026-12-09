/* The C runtime names 64-bit programs import (msvcrt and the api-ms-win-crt family). Windows long is 32-bit. */
#include "w64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <wchar.h>
#include <wctype.h>
#include <math.h>
#include <time.h>
#include <locale.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <sys/stat.h>
#include <utime.h>
typedef __builtin_ms_va_list mva;
extern int w64_argc; extern char **w64_argv;
int w64_hpath(const char *w, char *o, int n);
static char *path(const char *p) { static __thread char b[4][1024]; static __thread int k; char *o = b[k++ & 3]; if (!w64_hpath(p, o, 1024)) o[0] = 0; return o; }
/* printf with Windows rules: l is 32-bit, I64/ll/z/t/j/I are 64-bit, %s in a narrow format is narrow, %S/%ls is wide */
static int vfmt(char *out, size_t cap, const char *f, mva ap) {
    size_t n = 0; char sp[64], tmp[512];
#define PUT(c) do { if (n + 1 < cap) out[n] = (c); n++; } while (0)
    for (; *f; f++) {
        if (*f != '%') { PUT(*f); continue; }
        const char *s = f++; int k = 0; sp[k++] = '%';
        while (*f && strchr("-+ #0", *f) && k < 20) sp[k++] = *f++;
        for (int part = 0; part < 2; part++) {
            if (part) { if (*f != '.') break; sp[k++] = *f++; }
            if (*f == '*') { f++; k += snprintf(sp + k, 14, "%d", __builtin_va_arg(ap, int)); } else while (isdigit(*f) && k < 40) sp[k++] = *f++;
        }
        int w = 0, wide = 0;
        for (;;) { if (!strncmp(f, "I64", 3)) { w = 8; f += 3; } else if (!strncmp(f, "I32", 3)) f += 3; else if (!strncmp(f, "ll", 2)) { w = 8; f += 2; }
            else if (*f == 'z' || *f == 't' || *f == 'j' || *f == 'I') { w = 8; f++; } else if (*f == 'l' || *f == 'w') { wide = 1; f++; } else if (*f == 'h') { w = f[1] == 'h' ? 1 : 2; f += w == 1 ? 2 : 1; } else if (*f == 'L') f++; else break; }
        const char *r = tmp; char *big = 0; int len = 0;
        switch (*f) {
            case 'd': case 'i': { int64_t v = w == 8 ? __builtin_va_arg(ap, int64_t) : __builtin_va_arg(ap, int32_t); if (w == 2) v = (int16_t)v; if (w == 1) v = (int8_t)v; strcpy(sp + k, "lld"); len = snprintf(tmp, 512, sp, v); break; }
            case 'u': case 'x': case 'X': case 'o': { uint64_t v = w == 8 ? __builtin_va_arg(ap, uint64_t) : __builtin_va_arg(ap, uint32_t); if (w == 2) v = (uint16_t)v; if (w == 1) v = (uint8_t)v; snprintf(sp + k, 8, "ll%c", *f); len = snprintf(tmp, 512, sp, v); break; }
            case 'p': len = snprintf(tmp, 512, "%016llX", __builtin_va_arg(ap, uint64_t)); break;
            case 'c': case 'C': sp[k] = 'c'; sp[k + 1] = 0; len = snprintf(tmp, 512, sp, __builtin_va_arg(ap, int)); break;
            case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': sp[k] = *f; sp[k + 1] = 0; len = asprintf(&big, sp, __builtin_va_arg(ap, double)); r = big; break;
            case 'S': wide = !wide; /* fall through */
            case 's': { const char *v = __builtin_va_arg(ap, const char *); char *nar = 0;
                if (v && wide) { const uint16_t *u = (void *)v; size_t l = 0; while (u[l]) l++; nar = malloc(l * 3 + 1); char *q = nar; for (size_t i = 0; i < l; i++) { uint32_t c = u[i]; if (c < 0x80) *q++ = c; else if (c < 0x800) { *q++ = 0xc0 | c >> 6; *q++ = 0x80 | (c & 63); } else { *q++ = 0xe0 | c >> 12; *q++ = 0x80 | (c >> 6 & 63); *q++ = 0x80 | (c & 63); } } *q = 0; v = nar; }
                strcpy(sp + k, "s"); len = asprintf(&big, sp, v ? v : "(null)"); r = big; free(nar); break; }
            case 'n': __builtin_va_arg(ap, int *); continue;
            case '%': PUT('%'); continue;
            default: for (; s <= f && *s; s++) PUT(*s); if (!*f) f--; continue;
        }
        for (int i = 0; i < len; i++) PUT(r[i]);
        free(big);
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return (int)n;
}
static uint8_t g_iob[3][48];
/* the program's stderr: a private copy of fd 2 so the program may redirect its own. Made once for all threads,
   and never closed (fclose on it only flushes), so no caller is left holding a freed FILE. */
/* The environment a Windows program sees. It is built from scratch, not copied from the Mac: a program can log
   it or send it to a server, and the Mac's holds the account name, the home folder, the host name, ssh addresses
   and our own settings. A fixed Windows set comes first; a Mac variable passes only when its name is not a Mac
   or runtime one and its value names no home folder, account or host. The runtime itself reads the real one. */
#include <pwd.h>
static char **g_penv; static uint64_t g_pgen; static pthread_mutex_t g_penvm = PTHREAD_MUTEX_INITIALIZER;
static const char *const g_wenv[] = {"USERNAME=Player", "COMPUTERNAME=MAC", "USERDOMAIN=MAC", "USERPROFILE=C:\\daisy",
    "HOMEDRIVE=C:", "HOMEPATH=\\daisy", "APPDATA=C:\\daisy\\AppData", "LOCALAPPDATA=C:\\daisy\\AppData", "OS=Windows_NT",
    "SystemDrive=C:", "SystemRoot=C:\\Windows", "windir=C:\\Windows", "NUMBER_OF_PROCESSORS=8", "PROCESSOR_ARCHITECTURE=AMD64", 0};
static int env_mac(const char *kv) {
    static const char *const pre[] = {"W64_", "PE2_", "DAISY_", "SSH_", "XPC_", "__CF", "Apple_", "TERM", "SUDO_", "LC_", "LANG", "DYLD_", "MallocNano", "OBJC_", "NVMTL", "NVK_", "MTL_", 0};
    static const char *const name[] = {"USER", "LOGNAME", "HOME", "TMPDIR", "PWD", "OLDPWD", "SHELL", "MAIL", "PATH", "DISPLAY", "SECURITYSESSIONID",
        "LaunchInstanceID", "COMMAND_MODE", "SHLVL", "_", "HOSTNAME", "HOST", "EDITOR", "PAGER", "VISUAL", "MANPATH", "INFOPATH", "HOMEBREW_PREFIX", "HOMEBREW_CELLAR", "HOMEBREW_REPOSITORY", 0};
    const char *eq = strchr(kv, '='); size_t nl = eq ? (size_t)(eq - kv) : strlen(kv);
    for (int i = 0; pre[i]; i++) if (!strncmp(kv, pre[i], strlen(pre[i]))) return 1;
    for (int i = 0; name[i]; i++) if (strlen(name[i]) == nl && !strncasecmp(kv, name[i], nl)) return 1;
    for (int i = 0; g_wenv[i]; i++) if (!strncasecmp(kv, g_wenv[i], nl) && g_wenv[i][nl] == '=') return 1;   /* ours wins */
    const char *v = eq ? eq + 1 : ""; char h[256] = {0}; gethostname(h, sizeof h - 1); char *d = strchr(h, '.'); if (d) *d = 0;
    struct passwd *pw = getpwuid(getuid());
    const char *bad[] = {"/Users/", "/Volumes/", "/private/", "/var/", "/tmp/", "/opt/", pw ? pw->pw_name : 0, pw ? pw->pw_gecos : 0, pw ? pw->pw_dir : 0, h[0] ? h : 0};
    for (int i = 0; i < 10; i++) if (bad[i] && strlen(bad[i]) > 1 && strcasestr(v, bad[i])) return 1;
    return 0;
}
static void penv_build(void) {   /* called with g_penvm held; an old array is kept, a program may still hold it */
    extern char **environ; int n = 0, k = 0; while (environ[n]) n++; int w = 0; while (g_wenv[w]) w++;
    char **o = calloc(n + w + 3, sizeof *o);
    for (int i = 0; i < w; i++) o[k++] = (char *)g_wenv[i];
    int qt = 0, qv4 = 0;
    for (int i = 0; i < n; i++) if (!env_mac(environ[i])) { if (!strncmp(environ[i], "QT_QPA_PLATFORM=", 16)) qt = 1; if (!strncmp(environ[i], "QV4_FORCE_INTERPRETER=", 22)) qv4 = 1; o[k++] = strdup(environ[i]); }
    /* Qt 6.8 and later read fonts through DirectWrite, which DAISY does not have: with no font database Qt's text
       layout dereferences nothing (Audacity, OBS: "DWriteCreateFactory failed"). Qt's own option takes the GDI one,
       which reads the fonts through EnumFontFamiliesEx. Older Qt (GDI already) ignores the option. */
    if (!qt) o[k++] = "QT_QPA_PLATFORM=windows:fontengine=gdi";
    /* Qt QML's JIT writes machine code while it runs, which DAISY cannot rewrite (and arm64 cannot run): its interpreter */
    if (!qv4) o[k++] = "QV4_FORCE_INTERPRETER=1";
    g_penv = o; g_pgen++;
}
char **w64_penv(void) { pthread_mutex_lock(&g_penvm); if (!g_penv) penv_build(); char **r = g_penv; pthread_mutex_unlock(&g_penvm); return r; }
void w64_penv_changed(void) { pthread_mutex_lock(&g_penvm); penv_build(); pthread_mutex_unlock(&g_penvm); }
const char *w64_pgetenv(const char *n) {   /* Windows names are case-insensitive */
    if (!n) return 0; size_t l = strlen(n); char **e = w64_penv();
    for (int i = 0; e[i]; i++) if (!strncasecmp(e[i], n, l) && e[i][l] == '=') return e[i] + l + 1;
    return 0;
}
static int penv_set(int r) { w64_penv_changed(); return r; }
static FILE *g_errf; static void g_err_make(void) { g_errf = fdopen(dup(2), "w"); if (!g_errf) g_errf = stderr; else setvbuf(g_errf, 0, _IONBF, 0); }
static FILE *g_err(void) { static pthread_once_t o = PTHREAD_ONCE_INIT; pthread_once(&o, g_err_make); return g_errf; }
static FILE *F(void *p) { if (p == g_iob[0]) return stdin; if (p == g_iob[1]) return stdout; if (p == g_iob[2]) return g_err(); return p; }
static void *Fo(FILE *f) { return f == stdin ? (void *)g_iob[0] : f == stdout ? g_iob[1] : f == stderr || f == g_err() ? g_iob[2] : (void *)f; }
static int vfpr(void *f, const char *fmt, mva ap) { mva b; __builtin_ms_va_copy(b, ap); int n = vfmt(0, 0, fmt, b); char *s = malloc(n + 1); vfmt(s, n + 1, fmt, ap); fwrite(s, 1, n, F(f)); free(s); return n; }
#define C(nm, ret, ...) W64(msvcrt, nm, ret, __VA_ARGS__)
C(__iob_func, void *, void) { return g_iob; }
C(__acrt_iob_func, void *, uint32_t i) { return g_iob[i]; }
C(vfprintf, int, void *f, const char *s, mva ap) { return vfpr(f, s, ap); }
C(fprintf, int, void *f, const char *s, ...) { mva a; __builtin_ms_va_start(a, s); int n = vfpr(f, s, a); __builtin_ms_va_end(a); return n; }
C(printf, int, const char *s, ...) { mva a; __builtin_ms_va_start(a, s); int n = vfpr(g_iob[1], s, a); __builtin_ms_va_end(a); return n; }
C(sprintf, int, char *o, const char *s, ...) { mva a; __builtin_ms_va_start(a, s); int n = vfmt(o, 1u << 30, s, a); __builtin_ms_va_end(a); return n; }
C(__stdio_common_vsprintf, int, uint64_t opt, char *o, uint64_t cap, const char *s, void *loc, mva ap) { int n = vfmt(o, o ? cap : 0, s, ap); return (opt & 2) || (uint64_t)n < cap ? n : -1; }
C(__stdio_common_vsprintf_s, int, uint64_t opt, char *o, uint64_t cap, const char *s, void *loc, mva ap) { int n = vfmt(o, cap, s, ap); if ((uint64_t)n >= cap) { fprintf(stderr, "w64: vsprintf_s overflow\n"); abort(); } return n; }
C(__stdio_common_vfprintf, int, uint64_t opt, void *f, const char *s, void *loc, mva ap) { return vfpr(f, s, ap); }
C(fopen, void *, const char *p, const char *m) { return Fo(fopen(path(p), m)); }
C(freopen, void *, const char *p, const char *m, void *f) { return Fo(freopen(p ? path(p) : 0, m, F(f))); }
C(_fdopen, void *, int d, const char *m) { return Fo(fdopen(d, m)); }
C(fclose, int, void *f) { FILE *x = F(f); if (x == g_err() || x == stdin || x == stdout) return fflush(x); return fclose(x); }
C(fread, uint64_t, void *p, uint64_t a, uint64_t b, void *f) { return fread(p, a, b, F(f)); }
C(fwrite, uint64_t, const void *p, uint64_t a, uint64_t b, void *f) { return fwrite(p, a, b, F(f)); }
C(fseek, int, void *f, int32_t o, int w) { return fseek(F(f), o, w); }
C(_fseeki64, int, void *f, int64_t o, int w) { return fseeko(F(f), o, w); }
C(_ftelli64, int64_t, void *f) { return ftello(F(f)); }
C(ftell, int32_t, void *f) { return (int32_t)ftell(F(f)); }
C(fgetpos, int, void *f, int64_t *p) { *p = ftello(F(f)); return *p < 0; }
C(fsetpos, int, void *f, const int64_t *p) { return fseeko(F(f), *p, 0); }
C(feof, int, void *f) { return feof(F(f)); }
C(ferror, int, void *f) { return ferror(F(f)); }
C(clearerr, void, void *f) { clearerr(F(f)); }
C(fflush, int, void *f) { return fflush(f ? F(f) : 0); }
C(setvbuf, int, void *f, char *b, int m, uint64_t n) { return setvbuf(F(f), b, m == 0 ? _IOFBF : m == 4 ? _IONBF : _IOLBF, n); }
C(fgets, char *, char *b, int n, void *f) { return fgets(b, n, F(f)); }
C(fgetc, int, void *f) { return fgetc(F(f)); }
C(getc, int, void *f) { return getc(F(f)); }
C(getchar, int, void) { return getchar(); }
C(ungetc, int, int c, void *f) { return ungetc(c, F(f)); }
C(fputc, int, int c, void *f) { return fputc(c, F(f)); }
C(putc, int, int c, void *f) { return putc(c, F(f)); }
C(putchar, int, int c) { return putchar(c); }
C(fputs, int, const char *s, void *f) { return fputs(s, F(f)); }
C(puts, int, const char *s) { return puts(s); }
C(perror, void, const char *s) { perror(s); }
C(remove, int, const char *p) { return remove(path(p)); }
C(rename, int, const char *a, const char *b) { return rename(path(a), path(b)); }
C(_fileno, int, void *f) { return fileno(F(f)); }
C(_isatty, int, int d) { return isatty(d); }
C(_setmode, int, int d, int m) { return 0x8000; }
C(_get_osfhandle, int64_t, int d) { return d + 0x100; }
C(_open, int, const char *p, int fl, int mode) { int o = fl & 3; if (fl & 8) o |= O_APPEND; if (fl & 0x100) o |= O_CREAT; if (fl & 0x200) o |= O_TRUNC; if (fl & 0x400) o |= O_EXCL; return open(path(p), o, 0644); }
C(_close, int, int d) { return close(d); }
C(_read, int, int d, void *p, uint32_t n) { return (int)read(d, p, n); }
C(_write, int, int d, const void *p, uint32_t n) { return (int)write(d, p, n); }
C(_lseeki64, int64_t, int d, int64_t o, int w) { return lseek(d, o, w); }
C(_unlink, int, const char *p) { return unlink(path(p)); }
C(_chmod, int, const char *p, int m) { return chmod(path(p), m & 0200 ? 0644 : 0444); }
C(_mkdir, int, const char *p) { return mkdir(path(p), 0755); }
C(_commit, int, int d) { return fsync(d); }
C(_filelengthi64, int64_t, int d) { struct stat s; return fstat(d, &s) ? -1 : s.st_size; }
static void st(uint8_t *o, const struct stat *s) { memset(o, 0, 56); uint16_t m = (S_ISDIR(s->st_mode) ? 0x4000 : S_ISCHR(s->st_mode) ? 0x2000 : S_ISFIFO(s->st_mode) ? 0x1000 : 0x8000) | (s->st_mode & 0777); memcpy(o + 6, &m, 2); o[8] = 1; memcpy(o + 24, &s->st_size, 8); memcpy(o + 32, &s->st_atime, 8); memcpy(o + 40, &s->st_mtime, 8); memcpy(o + 48, &s->st_ctime, 8); }
C(_stat64, int, const char *p, uint8_t *o) { struct stat s; if (stat(path(p), &s)) return -1; st(o, &s); return 0; }
C(_fstat64, int, int d, uint8_t *o) { struct stat s; if (fstat(d, &s)) return -1; st(o, &s); return 0; }
C(_utime64, int, const char *p, const int64_t *t) { struct utimbuf u = {t ? t[0] : time(0), t ? t[1] : time(0)}; return utime(path(p), &u); }
C(__getmainargs, int, int *c, char ***v, char ***e, int g, void *s) { *c = w64_argc; *v = w64_argv; *e = w64_penv(); return 0; }
static char **g_env0; static int g_fm = 0x8000, g_cm;
W64ADDR(msvcrt, __initenv, &g_env0)
W64ADDR(msvcrt, _fmode, &g_fm)
W64ADDR(msvcrt, _commode, &g_cm)
C(__set_app_type, void, int t) {}
C(__setusermatherr, void, void *f) {}
C(_amsg_exit, void, int n) { fprintf(stderr, "w64: runtime error %d\n", n); exit(255); }
static WINAPI64 void (*g_ax[16384])(void); static int g_nax;
static void run_ax(void) { while (g_nax) A64_FN(g_ax[--g_nax])(); }
C(atexit, int, WINAPI64 void (*f)(void)) { if (g_nax == 64) return -1; g_ax[g_nax++] = f; return 0; }
C(_cexit, void, void) { run_ax(); fflush(0); }
C(exit, void, int c) { run_ax(); exit(c); }
C(_exit, void, int c) { fflush(0); _exit(c); }
void w64_last_cxx(char *o, int n);
/* names its caller and the C++ exception in flight, if any (a throw through a noexcept function lands here) */
C(terminate, void, void) { char x[300]; w64_last_cxx(x, sizeof x); const w64_mod *w64_mod_at(uint64_t), *m = w64_mod_at((uint64_t)__builtin_return_address(0));
    fprintf(stderr, "w64: terminate() called from %s+%#llx%s%s\n", m ? m->name : "?", m ? (uint64_t)__builtin_return_address(0) - m->base : (uint64_t)__builtin_return_address(0), x[0] ? "; last " : "", x); fflush(0); abort(); }
C(getenv, char *, const char *n) { return (char *)w64_pgetenv(n); }
C(system, int, const char *s) { return s ? -1 : 0; }
C(signal, void *, int s, void *h) { return 0; }
C(_XcptFilter, int, uint32_t c, void *p) { return 0; }
C(qsort, void, void *b, uint64_t n, uint64_t w, WINAPI64 int (*f)(const void *, const void *)) {
    qsort_b(b, n, w, ^int(const void *x, const void *y) { return f(x, y); }); }
static struct { const char *p[10]; char c[8]; const uint16_t *w[8]; } g_lc;
W64(msvcrt, localeconv, void *, void) { static const uint16_t dot[] = {'.', 0}, no[] = {0}; if (!g_lc.p[0]) { for (int i = 1; i < 10; i++) g_lc.p[i] = ""; memset(g_lc.c, 127, 8); for (int i = 0; i < 8; i++) g_lc.w[i] = i ? no : dot; g_lc.p[0] = "."; } return &g_lc; }
/* Every locale name is taken (and answered back), though the program keeps C behaviour: refusing one made the MSVC C++
   library throw "bad locale name" from std::locale, and inside a noexcept function that is terminate() */
static char g_lname[6][96] = {"C", "C", "C", "C", "C", "C"}; static pthread_mutex_t g_lnm = PTHREAD_MUTEX_INITIALIZER;
C(setlocale, char *, int c, const char *l) { if (c < 0 || c > 5) return 0; static __thread char out[96];
    pthread_mutex_lock(&g_lnm); if (l) { const char *n = *l ? l : "C"; if (c == 0) for (int i = 0; i < 6; i++) snprintf(g_lname[i], 96, "%s", n); else snprintf(g_lname[c], 96, "%s", n); }
    snprintf(out, sizeof out, "%s", g_lname[c]); pthread_mutex_unlock(&g_lnm); return out; }
C(___lc_codepage_func, uint32_t, void) { return 65001; }
C(___mb_cur_max_func, int, void) { return 1; }
C(clock, int32_t, void) { return (int32_t)(clock() / 1000); }
C(difftime64, double, int64_t a, int64_t b) { return (double)(a - b); }
C(_gmtime64, void *, const int64_t *t) { time_t v = *t; return gmtime(&v); }
C(_localtime64, void *, const int64_t *t) { time_t v = *t; return localtime(&v); }
C(_mktime64, int64_t, struct tm *t) { struct tm k = {0}; memcpy(&k, t, 36); int64_t r = mktime(&k); memcpy(t, &k, 36); return r; }
C(strftime, uint64_t, char *o, uint64_t n, const char *f, const struct tm *t) { struct tm k = {0}; memcpy(&k, t, 36); return strftime(o, n, f, &k); }
C(strerror, char *, int e) { return strerror(e); }
C(tmpnam, char *, char *b) { static char s[200]; char *o = b ? b : s; snprintf(o, b ? 260 : sizeof s, "%sw64XXXXXX", w64_tmpdir()); int d = mkstemp(o); if (d >= 0) close(d); return o; }
C(_strdup, char *, const char *s) { return strdup(s); }
C(_stricmp, int, const char *a, const char *b) { return strcasecmp(a, b); }
C(strcpy_s, int, char *d, uint64_t n, const char *s) { if (strlen(s) >= n) { if (n) *d = 0; return 34; } strcpy(d, s); return 0; }
C(wcslen, uint64_t, const uint16_t *s) { uint64_t n = 0; while (s[n]) n++; return n; }
C(wcsncmp, int, const uint16_t *a, const uint16_t *b, uint64_t n) { for (; n; n--, a++, b++) { if (*a != *b) return *a < *b ? -1 : 1; if (!*a) break; } return 0; }
C(iswctype, int, uint16_t c, int t) { return t & 1 ? c < 128 && isupper(c) : t & 2 ? c < 128 && islower(c) : t & 4 ? c < 128 && isdigit(c) : t & 8 ? c < 128 && isspace(c) : 0; }
#define S1(nm, ret, T) C(nm, ret, T a) { return nm(a); }
S1(isalnum, int, int) S1(isalpha, int, int) S1(iscntrl, int, int) S1(isgraph, int, int) S1(islower, int, int) S1(ispunct, int, int) S1(isspace, int, int) S1(isupper, int, int) S1(isxdigit, int, int) S1(tolower, int, int) S1(toupper, int, int) S1(isdigit, int, int)
S1(acos, double, double) S1(asin, double, double) S1(atan, double, double) S1(tan, double, double) S1(sin, double, double) S1(cos, double, double) S1(exp, double, double) S1(log, double, double) S1(log10, double, double) S1(sqrt, double, double) S1(floor, double, double) S1(ceil, double, double)
S1(sinf, float, float) S1(cosf, float, float) S1(tanf, float, float) S1(sqrtf, float, float) S1(expf, float, float) S1(logf, float, float)
S1(atol, int32_t, const char *) S1(atoi, int, const char *) S1(atof, double, const char *)
C(pow, double, double a, double b) { return pow(a, b); }
C(fmod, double, double a, double b) { return fmod(a, b); }
C(atan2, double, double a, double b) { return atan2(a, b); }
C(memcmp, int, const void *a, const void *b, uint64_t n) { return memcmp(a, b, n); }
C(strcpy, char *, char *a, const char *b) { return strcpy(a, b); }
C(strcoll, int, const char *a, const char *b) { return strcoll(a, b); }
C(strncmp, int, const char *a, const char *b, uint64_t n) { return strncmp(a, b, n); }
C(strchr, char *, const char *a, int c) { return strchr(a, c); }
C(strrchr, char *, const char *a, int c) { return strrchr(a, c); }
C(strstr, char *, const char *a, const char *b) { return strstr(a, b); }
C(strpbrk, char *, const char *a, const char *b) { return strpbrk(a, b); }
C(strspn, uint64_t, const char *a, const char *b) { return strspn(a, b); }
C(strcspn, uint64_t, const char *a, const char *b) { return strcspn(a, b); }
C(_beginthreadex, uint64_t, void *sa, uint32_t stk, WINAPI64 uint32_t (*f)(void *), void *arg, uint32_t fl, uint32_t *id) { uint64_t w64_thread_fl(void *, void *, uint32_t *, uint64_t, uint32_t); return w64_thread_fl((void *)f, arg, id, stk, fl); }
/* second group: what Microsoft's shader compiler and typical MSVC programs add */
#include <xlocale.h>
#include <wchar.h>
C(sprintf_s, int, char *o, uint64_t n, const char *s, ...) { mva a; __builtin_ms_va_start(a, s); int r = vfmt(o, n, s, a); __builtin_ms_va_end(a); return (uint64_t)r < n ? r : -1; }
C(vsprintf_s, int, char *o, uint64_t n, const char *s, mva a) { int r = vfmt(o, n, s, a); return (uint64_t)r < n ? r : -1; }
/* count _TRUNCATE (-1) cuts to the buffer and returns -1; the result is always terminated */
C(_vsnprintf_s, int, char *o, uint64_t n, uint64_t c, const char *f, mva a) { if (!o || !n) return -1; uint64_t lim = c == ~0ull || c + 1 > n ? n : c + 1; int r = vfmt(o, lim, f, a); if (r < 0 || (uint64_t)r >= lim) { o[lim - 1] = 0; return -1; } return r; }
C(_vsnprintf, int, char *o, uint64_t n, const char *s, mva a) { char *t; mva b; __builtin_ms_va_copy(b, a); int r = vfmt(0, 0, s, b); t = malloc(r + 1); vfmt(t, r + 1, s, a); if (o) memcpy(o, t, (uint64_t)r + 1 <= n ? (uint64_t)r + 1 : n); free(t); return (uint64_t)r <= n ? r : -1; }
static int vwfmt(uint16_t *o, uint64_t n, const uint16_t *f, mva a) {   /* in a wide format a bare %s is wide */
    size_t L = 0; while (f[L]) L++; char *g = malloc(2 * L + 1); size_t k = 0;
    for (size_t i = 0; i < L; i++) { if (f[i] == '%') { g[k++] = '%'; size_t j = i + 1; while (j < L && strchr("-+ #0123456789.*", (char)f[j]) && f[j] < 128) g[k++] = (char)f[j++]; if (j < L && f[j] == '%') g[k++] = '%'; else if (j < L) { if (f[j] == 's') g[k++] = 'l'; g[k++] = (char)f[j]; } i = j; } else g[k++] = (char)f[i]; }
    g[k] = 0; mva b; __builtin_ms_va_copy(b, a); int r = vfmt(0, 0, g, b); char *out = malloc((size_t)r + 1); vfmt(out, (size_t)r + 1, g, a); free(g);
    uint64_t i = 0; for (; i < (uint64_t)r && i + 1 < n; i++) o[i] = (uint8_t)out[i];
    if (n) o[i] = 0;
    free(out); return (uint64_t)r < n ? r : -1; }
C(swprintf_s, int, uint16_t *o, uint64_t n, const uint16_t *f, ...) { mva a; __builtin_ms_va_start(a, f); int r = vwfmt(o, n, f, a); __builtin_ms_va_end(a); return r; }
#define UP(n, ...) W64(USER32, n, int, __VA_ARGS__)
UP(wvsprintfA, char *o, const char *f, mva a) { return vfmt(o, 1024, f, a); }
UP(wvsprintfW, uint16_t *o, const uint16_t *f, mva a) { return vwfmt(o, 1024, f, a); }
UP(wsprintfA, char *o, const char *f, ...) { mva a; __builtin_ms_va_start(a, f); int r = vfmt(o, 1024, f, a); __builtin_ms_va_end(a); return r; }
UP(wsprintfW, uint16_t *o, const uint16_t *f, ...) { mva a; __builtin_ms_va_start(a, f); int r = vwfmt(o, 1024, f, a); __builtin_ms_va_end(a); return r; }
C(_vsnwprintf, int, uint16_t *o, uint64_t n, const uint16_t *f, mva a) { return vwfmt(o, n, f, a); }
C(_snwprintf_s, int, uint16_t *o, uint64_t n, uint64_t c, const uint16_t *f, ...) { mva a; __builtin_ms_va_start(a, f); int r = vwfmt(o, n, f, a); __builtin_ms_va_end(a); return r; }
static int vscanx(FILE *fp, const char *s, const char *f, mva a) { void *p[10]; for (int i = 0; i < 10; i++) p[i] = __builtin_va_arg(a, void *);
    char g[512]; int k = 0, ns = 0;   /* Windows l on an integer is 32-bit: drop it, whatever flags or width precede it */
    for (int i = 0; f[i] && k < 500; i++) {
        g[k++] = f[i]; if (f[i] != '%') continue;
        i++; int star = 0; while (f[i] == '*' || isdigit((uint8_t)f[i])) { star |= f[i] == '*'; if (k < 500) g[k++] = f[i]; i++; }
        if (f[i] == 'l' && f[i + 1] && strchr("diuxXon", f[i + 1])) i++;
        if (f[i] == 'S' || f[i] == 'C' || ((f[i] == 'l' || f[i] == 'w') && f[i + 1] && strchr("sc[", f[i + 1]))) { fprintf(stderr, "w64: sscanf wide string not handled\n"); abort(); }   /* 2-byte on Windows, 4-byte here */
        if (!f[i]) break;
        ns += f[i] != '%' && !star; if (k < 500) g[k++] = f[i];
    }
    g[k] = 0; if (ns > 10) { fprintf(stderr, "w64: sscanf with more than 10 values not handled\n"); abort(); }
    if (fp) return fscanf(fp, g, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9]);   /* fscanf: the same format rules */
    return sscanf(s, g, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9]); }
static int vscan(const char *s, const char *f, mva a) { return vscanx(0, s, f, a); }
C(sscanf, int, const char *s, const char *f, ...) { mva a; __builtin_ms_va_start(a, f); int r = vscan(s, f, a); __builtin_ms_va_end(a); return r; }
C(strcat_s, int, char *d, uint64_t n, const char *s) { if (strlen(d) + strlen(s) >= n) { *d = 0; return 34; } strcat(d, s); return 0; }
C(strncpy_s, int, char *d, uint64_t n, const char *s, uint64_t c) { uint64_t l = strnlen(s, c == ~0ull ? n - 1 : c); if (l >= n) { *d = 0; return 34; } memcpy(d, s, l); d[l] = 0; return 0; }
C(memcpy_s, int, void *d, uint64_t n, const void *s, uint64_t c) { if (c > n) return 34; memcpy(d, s, c); return 0; }
C(strnlen, uint64_t, const char *s, uint64_t n) { return strnlen(s, n); }
C(strtoul, uint32_t, const char *s, char **e, int b) { return (uint32_t)strtoul(s, e, b); }
C(strtol, int32_t, const char *s, char **e, int b) { return (int32_t)strtol(s, e, b); }
C(_strtoui64, uint64_t, const char *s, char **e, int b) { return strtoull(s, e, b); }
C(strtod, double, const char *s, char **e) { return strtod(s, e); }
C(_strnicmp, int, const char *a, const char *b, uint64_t n) { return strncasecmp(a, b, n); }
C(_memicmp, int, const uint8_t *a, const uint8_t *b, uint64_t n) { for (; n; n--, a++, b++) if (tolower(*a) != tolower(*b)) return tolower(*a) - tolower(*b); return 0; }
C(_mbscmp, int, const char *a, const char *b) { return strcmp(a, b); }
C(_mbstrlen, uint64_t, const char *s) { return strlen(s); }
C(bsearch, void *, const void *k, const void *b, uint64_t n, uint64_t w, WINAPI64 int (*f)(const void *, const void *)) { uint64_t lo = 0, hi = n; while (lo < hi) { uint64_t m = (lo + hi) / 2; const char *p = (const char *)b + m * w; int c = f(k, p); if (!c) return (void *)p; if (c < 0) hi = m; else lo = m + 1; } return 0; }
C(wcschr, const uint16_t *, const uint16_t *s, uint16_t c) { for (;; s++) { if (*s == c) return s; if (!*s) return 0; } }
C(wcsrchr, const uint16_t *, const uint16_t *s, uint16_t c) { const uint16_t *r = 0; for (;; s++) { if (*s == c) r = s; if (!*s) return r; } }
C(wcscpy_s, int, uint16_t *d, uint64_t n, const uint16_t *s) { uint64_t i = 0; for (; i < n; i++) if (!(d[i] = s[i])) return 0; if (n) *d = 0; return 34; }
C(wcscat_s, int, uint16_t *d, uint64_t n, const uint16_t *s) { uint64_t k = 0; while (k < n && d[k]) k++; for (; k < n; k++) if (!(d[k] = *s++)) return 0; if (n) *d = 0; return 34; }
C(wcsncpy_s, int, uint16_t *d, uint64_t n, const uint16_t *s, uint64_t c) { uint64_t i = 0; for (; i < n && i < c && s[i]; i++) d[i] = s[i]; if (i >= n) { *d = 0; return 34; } d[i] = 0; return 0; }
C(_wcsicmp, int, const uint16_t *a, const uint16_t *b) { for (;; a++, b++) { int x = *a < 128 ? tolower(*a) : *a, y = *b < 128 ? tolower(*b) : *b; if (x != y) return x - y; if (!x) return 0; } }
C(_wcsnicmp, int, const uint16_t *a, const uint16_t *b, uint64_t n) { for (; n; n--, a++, b++) { int x = *a < 128 ? tolower(*a) : *a, y = *b < 128 ? tolower(*b) : *b; if (x != y) return x - y; if (!x) return 0; } return 0; }
C(_wcsdup, uint16_t *, const uint16_t *s) { uint64_t n = 0; while (s[n]) n++; uint16_t *o = malloc(n * 2 + 2); memcpy(o, s, n * 2 + 2); return o; }
C(towlower, uint16_t, uint16_t c) { return c < 128 ? tolower(c) : c; }
C(iswdigit, int, uint16_t c) { return c >= '0' && c <= '9'; }
C(_finite, int, double x) { return isfinite(x); }
C(_isnan, int, double x) { return isnan(x); }
C(_fpclass, int, double x) { int s = signbit(x) != 0; switch (fpclassify(x)) { case FP_NAN: return 2; case FP_INFINITE: return s ? 4 : 0x200; case FP_ZERO: return s ? 0x20 : 0x40; case FP_SUBNORMAL: return s ? 0x10 : 0x80; default: return s ? 8 : 0x100; } }
#if W64_LIFTED
#define STMXCSR(m) ((m) = a64_cpu()->mxcsr)   /* the program's SSE status lives in its register file */
#define LDMXCSR(m) (a64_cpu()->mxcsr = (m))
#elif defined(__aarch64__)   /* a .NET program on arm64: no SSE; the status a caller sets is kept per thread */
static __thread uint32_t g_mxcsr = 0x1f80;
#define STMXCSR(m) ((m) = g_mxcsr)
#define LDMXCSR(m) (g_mxcsr = (m))
#else
#define STMXCSR(m) __asm__("stmxcsr %0" : "=m"(m))
#define LDMXCSR(m) __asm__("ldmxcsr %0" : : "m"(m))
#endif
C(_clearfp, uint32_t, void) { uint32_t m; STMXCSR(m); uint32_t o = m & 63; m &= ~63u; LDMXCSR(m); return (o & 1 ? 0x10 : 0) | (o & 4 ? 8 : 0) | (o & 8 ? 4 : 0) | (o & 16 ? 2 : 0) | (o & 32 ? 1 : 0); }
/* masks only: every float exception is masked on macOS and stays so; rounding is refused loudly */
C(_controlfp, uint32_t, uint32_t v, uint32_t m) { if ((m & 0x300) && (v & 0x300)) { fprintf(stderr, "w64: _controlfp rounding mode not handled\n"); abort(); } return 0x9001f; }
C(modf, double, double x, double *i) { return modf(x, i); }
S1(cosh, double, double) S1(sinh, double, double) S1(tanh, double, double) S1(floorf, float, float) S1(ceilf, float, float)
C(powf, float, float a, float b) { return powf(a, b); }
C(_onexit, void *, WINAPI64 int (*f)(void)) { if (g_nax < 16384) g_ax[g_nax++] = (void *)f; return (void *)f; }
C(__dllonexit, void *, void *f, void *a, void *b) { if (g_nax < 16384) g_ax[g_nax++] = f; return f; }
C(_purecall, int, void) { fprintf(stderr, "w64: pure virtual call\n"); abort(); }
static WINAPI64 void *op_new(uint64_t n) { void *p = malloc(n ? n : 1); if (!p) abort(); return p; }
static WINAPI64 void op_del(void *p) { free(p); }
static WINAPI64 void ti_dtor(void *p) {}
#define CXX(id, nm, f) __attribute__((used, section("__DATA,w64nat"))) static const w64_native r_cxx_##id = {"msvcrt.dll", nm, (void *)f};
CXX(1, "??2@YAPEAX_K@Z", op_new) CXX(2, "??_U@YAPEAX_K@Z", op_new) CXX(3, "??3@YAXPEAX@Z", op_del) CXX(4, "??_V@YAXPEAX@Z", op_del) CXX(5, "??1type_info@@UEAA@XZ", ti_dtor)
S1(abs, int, int) S1(exp2f, float, float) S1(log2f, float, float)
S1(fabs, double, double) S1(fabsf, float, float)
/* third group */
int w64_wide(const uint16_t *, char *, int); const char *w64_cmdline(void);
static char *wpath(const uint16_t *w) { char b[1024]; if (!w64_wide(w, b, 1024)) b[0] = 0; return path(b); }
static char *nrw(const uint16_t *w) { static __thread char b[64]; int i = 0; for (; w[i] && i < 63; i++) b[i] = (char)w[i]; b[i] = 0; return b; }
static char *g_acmd; __attribute__((constructor)) static void acmd(void) { g_acmd = "app.exe"; }
W64ADDR(msvcrt, _acmdln, &g_acmd)
static WINAPI64 void lci(void) {} static void *g_lci = (void *)lci; W64ADDR(msvcrt, __lconv_init, lci)
C(_aligned_malloc, void *, uint64_t n, uint64_t a) { void *p = 0; return posix_memalign(&p, a < 8 ? 8 : a, n ? n : 1) ? 0 : p; }
C(_aligned_free, void, void *p) { free(p); }
C(_assert, void, const char *m, const char *f, uint32_t l) { fprintf(stderr, "w64: assert %s %s:%u\n", m, f, l); abort(); }
void w64_tend(uint32_t);
C(_endthreadex, void, uint32_t c) { w64_tend(c); pthread_exit((void *)(uint64_t)c); }
C(_snprintf, int, char *o, uint64_t n, const char *s, ...) { mva a; __builtin_ms_va_start(a, s); int r = vfmt(o, n, s, a); __builtin_ms_va_end(a); return (uint64_t)r <= n ? r : -1; }
C(_strtoi64, int64_t, const char *s, char **e, int b) { return strtoll(s, e, b); }
C(_telli64, int64_t, int d) { return lseek(d, 0, SEEK_CUR); }
C(_wfopen, void *, const uint16_t *p, const uint16_t *m) { return Fo(fopen(wpath(p), nrw(m))); }
C(_wopen, int, const uint16_t *p, int fl, int mode) { int o = fl & 3; if (fl & 8) o |= O_APPEND; if (fl & 0x100) o |= O_CREAT; if (fl & 0x200) o |= O_TRUNC; if (fl & 0x400) o |= O_EXCL; return open(wpath(p), o, 0644); }
C(_wmkdir, int, const uint16_t *p) { return mkdir(wpath(p), 0755); }
C(_wchdir, int, const uint16_t *p) { return chdir(wpath(p)); }
C(_wchmod, int, const uint16_t *p, int m) { return 0; }
C(_wstat64, int, const uint16_t *p, uint8_t *o) { struct stat s; if (stat(wpath(p), &s)) return -1; st(o, &s); return 0; }
C(_wutime64, int, const uint16_t *p, const int64_t *t) { return 0; }
C(_wgetcwd, uint16_t *, uint16_t *b, int n) { WINAPI64 uint32_t (*f)(uint32_t, uint16_t *); void *w64_native_fn(const char *, const char *); f = w64_native_fn("KERNEL32.dll", "GetCurrentDirectoryW"); uint16_t t[1100]; int k = f(1100, t) + 1; if (!b) b = malloc((n > k ? n : k) * 2); else if (n < k) return 0; memcpy(b, t, k * 2); return b; }
C(_wfullpath, uint16_t *, uint16_t *o, const uint16_t *p, uint64_t n) { int w64_fullpath(const char *, char *, int), w64_wide(const uint16_t *, char *, int); WINAPI64 int (*mb)(uint32_t, uint32_t, const char *, int, uint16_t *, int); void *w64_native_fn(const char *, const char *); mb = w64_native_fn("KERNEL32.dll", "MultiByteToWideChar"); char b[1024], t[1100]; if (!w64_wide(p, b, 1024)) return 0; w64_fullpath(b, t, 1100); int k = mb(65001, 0, t, -1, 0, 0); if (!o) { n = k; o = malloc(n * 2); } if ((uint64_t)k > n) return 0; mb(65001, 0, t, -1, o, k); return o; }
C(frexp, double, double x, int *e) { return frexp(x, e); }
C(ldexp, double, double x, int e) { return ldexp(x, e); }
C(rand, int, void) { static __thread uint32_t s = 1; s = s * 214013 + 2531011; return s >> 16 & 0x7fff; }
C(srand, void, uint32_t v) {}
C(raise, int, int s) { fprintf(stderr, "w64: raise(%d)\n", s); abort(); }
C(strncpy, char *, char *d, const char *s, uint64_t n) { return strncpy(d, s, n); }
C(strcat, char *, char *d, const char *s) { return strcat(d, s); }
C(strncat, char *, char *d, const char *s, uint64_t n) { return strncat(d, s, n); }
C(strtok_s, char *, char *s, const char *d, char **c) { return strtok_r(s, d, c); }
C(strxfrm, uint64_t, char *d, const char *s, uint64_t n) { return strxfrm(d, s, n); }
C(towupper, uint16_t, uint16_t c) { return c < 128 ? toupper(c) : c; }
C(wcscat, uint16_t *, uint16_t *d, const uint16_t *s) { uint16_t *p = d; while (*p) p++; while ((*p++ = *s++)) ; return d; }
C(wcscpy, uint16_t *, uint16_t *d, const uint16_t *s) { uint16_t *p = d; while ((*p++ = *s++)) ; return d; }
C(wcscmp, int, const uint16_t *a, const uint16_t *b) { for (;; a++, b++) { if (*a != *b) return *a < *b ? -1 : 1; if (!*a) return 0; } }
C(wcscoll, int, const uint16_t *a, const uint16_t *b) { return w_msvcrt_wcscmp(a, b); }
C(wcsstr, const uint16_t *, const uint16_t *a, const uint16_t *b) { for (; ; a++) { uint64_t i = 0; while (b[i] && a[i] == b[i]) i++; if (!b[i]) return a; if (!*a) return 0; } }
C(wcsncpy, uint16_t *, uint16_t *d, const uint16_t *s, uint64_t n) { uint64_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; return d; }
C(wcsxfrm, uint64_t, uint16_t *d, const uint16_t *s, uint64_t n) { uint64_t l = 0; while (s[l]) l++; for (uint64_t i = 0; i <= l && i < n; i++) d[i] = s[i]; return l; }
C(wcstombs, uint64_t, char *d, const uint16_t *s, uint64_t n) { uint64_t i = 0; for (; s[i]; i++) if (d) { if (i == n) return n; d[i] = s[i] < 256 ? (char)s[i] : '?'; } if (d && i < n) d[i] = 0; return i; }
C(mbstowcs, uint64_t, uint16_t *d, const char *s, uint64_t n) { uint64_t i = 0; for (; s[i]; i++) if (d) { if (i == n) return n; d[i] = (uint8_t)s[i]; } if (d && i < n) d[i] = 0; return i; }
C(getwc, uint16_t, void *f) { int c = fgetc(F(f)); return c < 0 ? 0xffff : c; }
C(putwc, uint16_t, uint16_t c, void *f) { fputc(c, F(f)); return c; }
C(ungetwc, uint16_t, uint16_t c, void *f) { ungetc(c, F(f)); return c; }
C(_isctype, int, int c, int m) { return c < 0 || c > 127 ? 0 : (m & 1 && isupper(c)) || (m & 2 && islower(c)) || (m & 4 && isdigit(c)) || (m & 8 && isspace(c)) || (m & 0x10 && ispunct(c)) || (m & 0x20 && iscntrl(c)) || (m & 0x40 && c == ' ') || (m & 0x80 && isxdigit(c)); }
static char *num(uint64_t v, int neg, char *o, int b) { char t[70]; int k = 0; do { t[k++] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % b]; v /= b; } while (v); char *p = o; if (neg) *p++ = '-'; while (k) *p++ = t[--k]; *p = 0; return o; }
C(_i64toa, char *, int64_t v, char *o, int b) { return num(b == 10 && v < 0 ? -(uint64_t)v : (uint64_t)v, b == 10 && v < 0, o, b); }
C(_ui64toa, char *, uint64_t v, char *o, int b) { return num(v, 0, o, b); }
C(_ltoa, char *, int32_t v, char *o, int b) { return num(b == 10 && v < 0 ? -(int64_t)v : (uint32_t)v, b == 10 && v < 0, o, b); }
C(_itoa, char *, int32_t v, char *o, int b) { return num(b == 10 && v < 0 ? -(int64_t)v : (uint32_t)v, b == 10 && v < 0, o, b); }
C(_ultoa, char *, uint32_t v, char *o, int b) { return num(v, 0, o, b); }
C(_strrev, char *, char *s) { for (size_t i = 0, n = strlen(s); i < n / 2; i++) { char c = s[i]; s[i] = s[n - 1 - i]; s[n - 1 - i] = c; } return s; }
C(_strupr, char *, char *s) { for (char *p = s; *p; p++) *p = toupper(*p); return s; }
C(_strlwr, char *, char *s) { for (char *p = s; *p; p++) *p = tolower(*p); return s; }
C(isprint, int, int c) { return isprint(c); }
C(_getpid, int, void) { return getpid(); }
C(_ftime64, void, uint8_t *o) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); memset(o, 0, 16); int64_t s = t.tv_sec; memcpy(o, &s, 8); uint16_t m = t.tv_nsec / 1000000; memcpy(o + 8, &m, 2); }
S1(sinhf, float, float) S1(atanf, float, float) S1(acosf, float, float) S1(asinf, float, float) S1(log10f, float, float) S1(round, double, double) S1(trunc, double, double)
C(fmodf, float, float a, float b) { return fmodf(a, b); }
C(atan2f, float, float a, float b) { return atan2f(a, b); }
/* per-thread storage of the mingw runtime: {size, align, key, initial value} */
W64(libgcc_s_seh_1, __emutls_get_address, void *, uint64_t *c) { static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; static pthread_key_t k; static int made; static uint64_t next; pthread_mutex_lock(&m); if (!made) { pthread_key_create(&k, 0); made = 1; } if (!c[2]) c[2] = ++next; pthread_mutex_unlock(&m); void **t = pthread_getspecific(k); if (!t) { t = calloc(256, 8); pthread_setspecific(k, t); } if (c[2] >= 256) abort(); if (!t[c[2]]) { t[c[2]] = calloc(1, c[0]); if (c[3]) memcpy(t[c[2]], (void *)c[3], c[0]); } return t[c[2]]; }

/* ---- the newer C runtime (ucrt) */
C(_set_app_type, void, int t) {}
C(_initterm_e, int, WINAPI64 int (**a)(void), WINAPI64 int (**e)(void)) { for (; a < e; a++) if (*a) { int r = (*a)(); if (r) return r; } return 0; }
static void *g_atx[1 << 18]; static int g_natx; static pthread_mutex_t g_atm = PTHREAD_MUTEX_INITIALIZER;
static void run_atx(void) { for (;;) { pthread_mutex_lock(&g_atm); void *f = g_natx ? g_atx[--g_natx] : 0; pthread_mutex_unlock(&g_atm); if (!f) break; ((WINAPI64 void (*)(void))A64_FN(f))(); } }
static int addatx(void *f) { pthread_mutex_lock(&g_atm); int ok = g_natx < 1 << 18; if (ok) g_atx[g_natx++] = f; pthread_mutex_unlock(&g_atm); return ok ? 0 : -1; }
C(_crt_atexit, int, void *f) { return addatx(f); }
C(_crt_at_quick_exit, int, void *f) { return 0; }
C(_initialize_onexit_table, int, void **t) { t[0] = t[1] = t[2] = 0; return 0; }
C(_register_onexit_function, int, void ***t, void *f) { size_t n = t[0] ? t[1] - t[0] : 0; t[0] = realloc(t[0], (n + 1) * 8); t[0][n] = f; t[1] = t[2] = t[0] + n + 1; return 0; }
C(_execute_onexit_table, int, void ***t) { while (t[0] && t[1] > t[0]) { void *f = *--t[1]; if (f) ((WINAPI64 void (*)(void))A64_FN(f))(); } free(t[0]); t[0] = t[1] = 0; return 0; }
C(_initialize_narrow_environment, int, void) { return 0; }
C(_initialize_wide_environment, int, void) { return 0; }
C(_configure_narrow_argv, int, int m) { return 0; }
C(_configure_wide_argv, int, int m) { return 0; }
C(_set_invalid_parameter_handler, void *, void *f) { return 0; }
C(_seh_filter_exe, int, uint32_t c, void *p) { return 0; }
C(_seh_filter_dll, int, uint32_t c, void *p) { return 0; }
static uint16_t **g_wargv;
C(__p___argc, int *, void) { return &w64_argc; }
C(__p___argv, char ***, void) { return &w64_argv; }
C(__p___wargv, uint16_t ***, void) { if (!g_wargv) { g_wargv = calloc(w64_argc + 1, 8); for (int i = 0; i < w64_argc; i++) { size_t n = strlen(w64_argv[i]); g_wargv[i] = malloc(n * 2 + 2); for (size_t k = 0; k <= n; k++) g_wargv[i][k] = (uint8_t)w64_argv[i][k]; } } return &g_wargv; }
C(__p__acmdln, char **, void) { w64_cmdline(); static char *p; p = (char *)w64_cmdline(); return &p; }
C(__p__commode, int *, void) { return &g_cm; }
C(__p__fmode, int *, void) { return &g_fm; }
C(__p__environ, char ***, void) { w64_penv(); return &g_penv; }
C(__p__wenviron, uint16_t ***, void) { static uint16_t **w; static uint64_t gen; char **environ = w64_penv(); if (!w || gen != g_pgen) { gen = g_pgen; int n = 0; while (environ[n]) n++; w = calloc(n + 1, 8); for (int i = 0; i < n; i++) { size_t l = strlen(environ[i]); w[i] = malloc(l * 2 + 2); for (size_t k = 0; k <= l; k++) w[i][k] = (uint8_t)environ[i][k]; } } return &w; }
static char g_wmcmd[4096]; static uint16_t g_wmw[4096];
C(_get_narrow_winmain_command_line, char *, void) { const char *c = w64_cmdline(); if (*c == '"') { c = strchr(c + 1, '"'); c = c ? c + 1 : ""; } while (*c == ' ') c++; snprintf(g_wmcmd, 4096, "%s", c); return g_wmcmd; }
C(_get_wide_winmain_command_line, uint16_t *, void) { char *c = w_msvcrt__get_narrow_winmain_command_line(); int i = 0; for (; c[i]; i++) g_wmw[i] = (uint8_t)c[i]; g_wmw[i] = 0; return g_wmw; }
C(_register_thread_local_exe_atexit_callback, void, void *f) {}
C(_set_errno, int, int e) { errno = e; return 0; }
C(_get_errno, int, int *e) { *e = errno; return 0; }
C(__doserrno, uint32_t *, void) { return (uint32_t *)(w64_teb() + 0x68); }
C(_c_exit, void, void) {}
C(_Exit, void, int c) { fflush(0); _exit(c); }
C(_wassert, void, const uint16_t *m, const uint16_t *f, uint32_t l) { fprintf(stderr, "w64: assert %s line %u\n", nrw(m), l); abort(); }
C(_invalid_parameter_noinfo, void, void) { errno = EINVAL; }
C(_invalid_parameter_noinfo_noreturn, void, void) { fprintf(stderr, "w64: invalid parameter\n"); abort(); }
C(_set_new_handler, void *, void *f) { return 0; }
C(_set_new_mode, int, int m) { return 0; }
C(_callnewh, int, uint64_t n) { return 0; }
C(_set_abort_behavior, uint32_t, uint32_t a, uint32_t b) { return 0; }
C(_fpreset, void, void) {}
C(_configthreadlocale, int, int m) { return 2; }
C(_wsetlocale, uint16_t *, int c, const uint16_t *l) { static uint16_t v[] = {'C', 0}; return v; }
C(_lock_locales, void, void) {}
C(_unlock_locales, void, void) {}
C(___lc_locale_name_func, uint16_t **, void) { static uint16_t *n[6]; return n; }
C(___lc_collate_cp_func, uint32_t, void) { return 0; }
static uint16_t g_ct[257]; static uint16_t *g_ctp; static void mkct(void) { if (g_ctp) return; for (int c = 0; c < 128; c++) g_ct[c + 1] = (isupper(c) ? 1 : 0) | (islower(c) ? 2 : 0) | (isdigit(c) ? 4 : 0) | (isspace(c) ? 8 : 0) | (ispunct(c) ? 16 : 0) | (iscntrl(c) ? 32 : 0) | (c == ' ' ? 64 : 0) | (isxdigit(c) ? 128 : 0) | (isalpha(c) ? 0x100 : 0); g_ctp = g_ct + 1; }
C(__pctype_func, uint16_t *, void) { mkct(); return g_ctp; }
C(_ismbblead, int, uint32_t c) { return 0; }
static char **g_argvp; static int g_argcv; static void *g_iobp = g_iob; static int g_mbmax = 1, g_nerr = 43;
W64ADDR(msvcrt, __argv, &w64_argv) W64ADDR(msvcrt, __argc, &w64_argc) W64ADDR(msvcrt, _iob, g_iob) W64ADDR(msvcrt, __mb_cur_max, &g_mbmax) W64ADDR(msvcrt, _sys_nerr, &g_nerr)
C(strerror_s, int, char *o, uint64_t n, int e) { snprintf(o, n, "%s", strerror(e)); return 0; }
static char *w2n(const uint16_t *w) { size_t n = 0; while (w[n]) n++; char *o = malloc(n * 3 + 1), *q = o; for (size_t i = 0; i < n; i++) { uint32_t c = w[i]; if (c < 0x80) *q++ = c; else if (c < 0x800) { *q++ = 0xc0 | c >> 6; *q++ = 0x80 | (c & 63); } else { *q++ = 0xe0 | c >> 12; *q++ = 0x80 | (c >> 6 & 63); *q++ = 0x80 | (c & 63); } } *q = 0; return o; }
static int vwpr(void *f, const uint16_t *s, mva ap) { char *n = w2n(s), *g = malloc(strlen(n) * 2 + 1); size_t k = 0; for (size_t i = 0; n[i]; i++) { if (n[i] == '%') { g[k++] = '%'; i++; while (n[i] && strchr("-+ #0123456789.*", n[i])) g[k++] = n[i++]; if (n[i] == 's') g[k++] = 'l'; if (!n[i]) break; } g[k++] = n[i]; } g[k] = 0; int r = vfpr(f, g, ap); free(n); free(g); return r; }
C(__stdio_common_vfwprintf, int, uint64_t o, void *f, const uint16_t *s, void *l, mva ap) { return vwpr(f, s, ap); }
C(fwprintf, int, void *f, const uint16_t *s, ...) { mva a; __builtin_ms_va_start(a, s); int r = vwpr(f, s, a); __builtin_ms_va_end(a); return r; }
C(__stdio_common_vswprintf, int, uint64_t opt, uint16_t *o, uint64_t n, const uint16_t *f, void *l, mva a) { if (!o || !n) { mva b; __builtin_ms_va_copy(b, a); uint16_t t[1]; char *nf = w2n(f), *g = malloc(strlen(nf) * 2 + 1); size_t k = 0; for (size_t i = 0; nf[i]; i++) { if (nf[i] == 's' && i && nf[i - 1] == '%') g[k++] = 'l'; g[k++] = nf[i]; } g[k] = 0; int r = vfmt(0, 0, g, b); free(nf); free(g); (void)t; return r; } return vwfmt(o, n, f, a); }
C(__stdio_common_vswprintf_s, int, uint64_t opt, uint16_t *o, uint64_t n, const uint16_t *f, void *l, mva a) { return vwfmt(o, n, f, a); }
C(__stdio_common_vsnwprintf_s, int, uint64_t opt, uint16_t *o, uint64_t n, uint64_t c, const uint16_t *f, void *l, mva a) { return vwfmt(o, n, f, a); }
C(__stdio_common_vsnprintf_s, int, uint64_t opt, char *o, uint64_t n, uint64_t c, const char *f, void *l, mva a) { int r = vfmt(o, n, f, a); return (uint64_t)r < n ? r : -1; }
C(__stdio_common_vsscanf, int, uint64_t opt, const char *s, uint64_t n, const char *f, void *l, mva a) { if (n == ~0ull) return vscan(s, f, a); char *t = strndup(s, n); int r = vscan(t, f, a); free(t); return r; }
C(_vscprintf, int, const char *f, mva a) { return vfmt(0, 0, f, a); }
C(vsprintf, int, char *o, const char *f, mva a) { return vfmt(o, 1u << 30, f, a); }
C(_snwprintf, int, uint16_t *o, uint64_t n, const uint16_t *f, ...) { mva a; __builtin_ms_va_start(a, f); int r = vwfmt(o, n, f, a); __builtin_ms_va_end(a); return r; }
C(fputws, int, const uint16_t *s, void *f) { char *n = w2n(s); int r = fputs(n, F(f)); free(n); return r; }
C(fputwc, uint16_t, uint16_t c, void *f) { fputc(c, F(f)); return c; }
C(fgetwc, uint16_t, void *f) { int c = fgetc(F(f)); return c < 0 ? 0xffff : c; }
C(rewind, void, void *f) { rewind(F(f)); }
C(setbuf, void, void *f, char *b) { setbuf(F(f), b); }
C(freopen_s, int, void **o, const char *p, const char *m, void *f) { FILE *r = freopen(path(p), m, F(f)); *o = r ? Fo(r) : 0; return r ? 0 : errno; }
C(fopen_s, int, void **o, const char *p, const char *m) { FILE *r = fopen(path(p), m); *o = r ? Fo(r) : 0; return r ? 0 : errno; }
C(_wfopen_s, int, void **o, const uint16_t *p, const uint16_t *m) { FILE *r = fopen(wpath(p), nrw(m)); *o = r ? Fo(r) : 0; return r ? 0 : errno; }
C(_wfreopen, void *, const uint16_t *p, const uint16_t *m, void *f) { FILE *r = freopen(wpath(p), nrw(m), F(f)); return r ? Fo(r) : 0; }
C(_wfsopen, void *, const uint16_t *p, const uint16_t *m, int s) { FILE *r = fopen(wpath(p), nrw(m)); return r ? Fo(r) : 0; }
C(_fsopen, void *, const char *p, const char *m, int s) { FILE *r = fopen(path(p), m); return r ? Fo(r) : 0; }
static int oflags(int fl) { int o = fl & 3; if (fl & 8) o |= O_APPEND; if (fl & 0x100) o |= O_CREAT; if (fl & 0x200) o |= O_TRUNC; if (fl & 0x400) o |= O_EXCL; return o; }
C(_wsopen_s, int, int *d, const uint16_t *p, int fl, int s, int m) { *d = open(wpath(p), oflags(fl), 0644); return *d < 0 ? errno : 0; }
C(_sopen_s, int, int *d, const char *p, int fl, int s, int m) { *d = open(path(p), oflags(fl), 0644); return *d < 0 ? errno : 0; }
C(_sopen, int, const char *p, int fl, int s, int m) { return open(path(p), oflags(fl), 0644); }
C(_wsopen, int, const uint16_t *p, int fl, int s, int m) { return open(wpath(p), oflags(fl), 0644); }
/* the UCRT's _wsopen_s/_sopen_s call these: wxWidgets' wxFile opens through them (missing, every wxFile read failed and
   Audacity read its Nyquist plug-ins as ill-formed) */
C(_wsopen_dispatch, int, const uint16_t *p, int fl, int s, int m, int *d, int sec) { *d = open(wpath(p), oflags(fl), 0644); return *d < 0 ? errno : 0; }
C(_sopen_dispatch, int, const char *p, int fl, int s, int m, int *d, int sec) { *d = open(path(p), oflags(fl), 0644); return *d < 0 ? errno : 0; }
C(_eof, int, int d) { off_t c = lseek(d, 0, SEEK_CUR), e = c < 0 ? -1 : lseek(d, 0, SEEK_END); if (c < 0 || e < 0) return -1; lseek(d, c, SEEK_SET); return c >= e; }
/* the positional (_p) printf forms: same output for the ordinary formats programs pass them */
C(__stdio_common_vsprintf_p, int, uint64_t opt, char *o, uint64_t cap, const char *f, void *l, mva a) { return w_msvcrt___stdio_common_vsprintf(opt, o, cap, f, l, a); }
C(__stdio_common_vswprintf_p, int, uint64_t opt, uint16_t *o, uint64_t n, const uint16_t *f, void *l, mva a) { return w_msvcrt___stdio_common_vswprintf(opt, o, n, f, l, a); }
C(_chsize, int, int d, int32_t n) { return ftruncate(d, n); }
C(_chsize_s, int, int d, int64_t n) { return ftruncate(d, n) ? errno : 0; }
C(_set_fmode, int, int m) { return 0; }
C(_open_osfhandle, int, int64_t h, int f) { return (int)h - 0x100; }
C(_lseek, int32_t, int d, int32_t o, int w) { return (int32_t)lseek(d, o, w); }
C(_dup, int, int d) { return dup(d); }
C(_dup2, int, int a, int b) { return dup2(a, b) < 0 ? -1 : 0; }
C(_kbhit, int, void) { return 0; }
C(_getcwd, char *, char *b, int n) { const char *w64_cwdwin(void), *c = w64_cwdwin(); int k = strlen(c) + 1; if (!b) b = malloc(n > k ? n : k); else if (n < k) return 0; strcpy(b, c); return b; }
C(_chdir, int, const char *p) { return chdir(path(p)); }
C(_access, int, const char *p, int m) { return access(path(p), m & 6 ? m & 6 : F_OK); }
C(_waccess, int, const uint16_t *p, int m) { return access(wpath(p), m & 6 ? m & 6 : F_OK); }
C(_lock_file, void, void *f) { flockfile(F(f)); }
C(_unlock_file, void, void *f) { funlockfile(F(f)); }
C(_get_stream_buffer_pointers, int, void *f, void *a, void *b, void *c) { static char *z1, *z2; static int n; *(void **)a = &z1; *(void **)b = &z2; *(void **)c = &n; return 0; }
C(_fullpath, char *, char *o, const char *p, uint64_t n) { int w64_fullpath(const char *, char *, int); char t[1100]; w64_fullpath(p, t, 1100); if (!o) { n = strlen(t) + 1; o = malloc(n); } snprintf(o, n, "%s", t); return o; }
C(_wunlink, int, const uint16_t *p) { return unlink(wpath(p)); }
C(_wremove, int, const uint16_t *p) { return remove(wpath(p)); }
C(_wrmdir, int, const uint16_t *p) { return rmdir(wpath(p)); }
C(_rmdir, int, const char *p) { return rmdir(path(p)); }
C(_wrename, int, const uint16_t *a, const uint16_t *b) { return rename(wpath(a), wpath(b)); }
C(_umask, int, int m) { return 0; }
C(_getdrive, int, void) { return 3; }
/* stat with 32-bit times or sizes: {dev4 ino2 mode2 nlink2 uid2 gid2 pad2 rdev4 size4 pad4 times8x3} */
static void st6432(uint8_t *o, const struct stat *s) { st(o, s); uint8_t t[48] = {0}; memcpy(t, o, 20); uint32_t z = (uint32_t)s->st_size; memcpy(t + 20, &z, 4); memcpy(t + 24, o + 32, 24); memcpy(o, t, 48); }
C(_stat64i32, int, const char *p, uint8_t *o) { struct stat s; uint8_t b[64]; if (stat(path(p), &s)) return -1; st6432(b, &s); memcpy(o, b, 48); return 0; }
C(_wstat64i32, int, const uint16_t *p, uint8_t *o) { struct stat s; uint8_t b[64]; if (stat(wpath(p), &s)) return -1; st6432(b, &s); memcpy(o, b, 48); return 0; }
C(_fstat64i32, int, int d, uint8_t *o) { struct stat s; uint8_t b[64]; if (fstat(d, &s)) return -1; st6432(b, &s); memcpy(o, b, 48); return 0; }
/* time */
C(_localtime64_s, int, struct tm *o, const int64_t *t) { time_t v = *t; struct tm k; localtime_r(&v, &k); memcpy(o, &k, 36); return 0; }
C(_gmtime64_s, int, struct tm *o, const int64_t *t) { time_t v = *t; struct tm k; gmtime_r(&v, &k); memcpy(o, &k, 36); return 0; }
C(_mkgmtime64, int64_t, struct tm *t) { struct tm k = {0}; memcpy(&k, t, 36); int64_t r = timegm(&k); memcpy(t, &k, 36); return r; }
C(_time32, int32_t, int32_t *t) { int32_t v = (int32_t)time(0); if (t) *t = v; return v; }
C(_difftime64, double, int64_t a, int64_t b) { return (double)(a - b); }
C(difftime, double, int32_t a, int32_t b) { return (double)(a - b); }
C(_tzset, void, void) { tzset(); }
C(__timezone, int32_t *, void) { static int32_t z; time_t t = time(0); z = -(int32_t)localtime(&t)->tm_gmtoff; return &z; }
C(__daylight, int *, void) { static int z; return &z; }
C(__tzname, char **, void) { return tzname; }
C(wcsftime, uint64_t, uint16_t *o, uint64_t n, const uint16_t *f, const struct tm *t) { char *nf = w2n(f), b[512]; struct tm k = {0}; memcpy(&k, t, 36); size_t r = strftime(b, 512, nf, &k); free(nf); if (r >= n) return 0; for (size_t i = 0; i <= r; i++) o[i] = (uint8_t)b[i]; return r; }
/* conversions and strings */
C(strtoll, int64_t, const char *s, char **e, int b) { return strtoll(s, e, b); }
C(strtoull, uint64_t, const char *s, char **e, int b) { return strtoull(s, e, b); }
C(strtof, float, const char *s, char **e) { return strtof(s, e); }
static char *wnum(const uint16_t *s, char *b) { int i = 0; for (; i < 120 && s[i] && s[i] < 128; i++) b[i] = (char)s[i]; b[i] = 0; return b; }
C(wcstol, int32_t, const uint16_t *s, uint16_t **e, int r) { char b[128], *x; long v = strtol(wnum(s, b), &x, r); if (e) *e = (uint16_t *)s + (x - b); return (int32_t)v; }
C(wcstoul, uint32_t, const uint16_t *s, uint16_t **e, int r) { char b[128], *x; unsigned long v = strtoul(wnum(s, b), &x, r); if (e) *e = (uint16_t *)s + (x - b); return (uint32_t)v; }
C(wcstod, double, const uint16_t *s, uint16_t **e) { char b[128], *x; double v = strtod(wnum(s, b), &x); if (e) *e = (uint16_t *)s + (x - b); return v; }
C(wcstof, float, const uint16_t *s, uint16_t **e) { return (float)w_msvcrt_wcstod(s, e); }
C(_wtoi, int, const uint16_t *s) { char b[128]; return atoi(wnum(s, b)); }
C(mbrtowc, uint64_t, uint16_t *o, const char *s, uint64_t n, void *st_) { if (!s || !n) return s ? ~1ull : 0; if (o) *o = (uint8_t)*s; return *s != 0; }
C(mbrlen, uint64_t, const char *s, uint64_t n, void *st_) { return s && n && *s; }
/* one byte is one character here, as in mbrtowc above (Luanti calls the locale form) */
C(mbtowc, int, uint16_t *o, const char *s, uint64_t n) { if (!s) return 0; if (!n) return -1; if (o) *o = (uint8_t)*s; return *s != 0; }
C(_mbtowc_l, int, uint16_t *o, const char *s, uint64_t n, void *loc) { if (!s) return 0; if (!n) return -1; if (o) *o = (uint8_t)*s; return *s != 0; }
C(wcrtomb, uint64_t, char *o, uint16_t c, void *st_) { if (o) *o = c < 256 ? (char)c : '?'; return 1; }
C(wctomb, int, char *o, uint16_t c) { if (o) *o = c < 256 ? (char)c : '?'; return o != 0; }
C(mbsrtowcs, uint64_t, uint16_t *o, const char **s, uint64_t n, void *st_) { uint64_t r = w_msvcrt_mbstowcs(o, *s, n); if (o) *s = 0; return r; }
C(wcstombs_s, int, uint64_t *r, char *d, uint64_t n, const uint16_t *s, uint64_t c) { uint64_t k = w_msvcrt_wcstombs(d, s, d ? n : 0); if (r) *r = k + 1; return d && k >= n ? 34 : 0; }
C(mbstowcs_s, int, uint64_t *r, uint16_t *d, uint64_t n, const char *s, uint64_t c) { uint64_t k = strlen(s); if (r) *r = k + 1; if (d) { if (k >= n) return 34; w_msvcrt_mbstowcs(d, s, n); } return 0; }
C(wcsnlen, uint64_t, const uint16_t *s, uint64_t n) { uint64_t i = 0; while (i < n && s[i]) i++; return i; }
C(wcsspn, uint64_t, const uint16_t *s, const uint16_t *a) { uint64_t i = 0; for (; s[i]; i++) { const uint16_t *p = a; while (*p && *p != s[i]) p++; if (!*p) break; } return i; }
C(wcspbrk, const uint16_t *, const uint16_t *s, const uint16_t *a) { for (; *s; s++) for (const uint16_t *p = a; *p; p++) if (*p == *s) return s; return 0; }
C(wctype, int, const char *n) { return !strcmp(n, "upper") ? 1 : !strcmp(n, "lower") ? 2 : !strcmp(n, "digit") ? 4 : !strcmp(n, "space") ? 8 : !strcmp(n, "punct") ? 16 : !strcmp(n, "alpha") ? 0x103 : 0; }
C(iswspace, int, uint16_t c) { return c < 128 && isspace(c); }
C(iswalpha, int, uint16_t c) { return c < 128 && isalpha(c); }
C(iswalnum, int, uint16_t c) { return c < 128 && isalnum(c); }
C(isblank, int, int c) { return c == ' ' || c == '\t'; }
C(strtok, char *, char *s, const char *d) { static __thread char *c; return strtok_r(s, d, &c); }
C(_memccpy, void *, void *d, const void *s, int c, uint64_t n) { return memccpy(d, s, c, n); }
C(__strncnt, uint64_t, const char *s, uint64_t n) { return strnlen(s, n); }
C(_wgetenv, uint16_t *, const uint16_t *n) { const char *v = w64_pgetenv(nrw(n)); if (!v) return 0; static __thread uint16_t b[2048]; int i = 0; for (; v[i] && i < 2047; i++) b[i] = (uint8_t)v[i]; b[i] = 0; return b; }
C(_putenv, int, char *s) { return penv_set(putenv(strdup(s))); }
C(_wputenv, int, const uint16_t *s) { return penv_set(putenv(w2n(s))); }
C(getenv_s, int, uint64_t *r, char *o, uint64_t n, const char *v) { const char *e = w64_pgetenv(v); *r = e ? strlen(e) + 1 : 0; if (e && o && strlen(e) < n) strcpy(o, e); return 0; }
C(rand_s, int, uint32_t *o) { arc4random_buf(o, 4); return 0; }
C(_byteswap_ushort, uint16_t, uint16_t v) { return __builtin_bswap16(v); }
C(_byteswap_ulong, uint32_t, uint32_t v) { return __builtin_bswap32(v); }
C(_byteswap_uint64, uint64_t, uint64_t v) { return __builtin_bswap64(v); }
C(_msize, uint64_t, void *p) { size_t malloc_size(const void *); return malloc_size(p); }
C(_recalloc, void *, void *p, uint64_t a, uint64_t b) { return realloc(p, a * b); }
W64(KERNEL32, HeapSize, uint64_t, void *h, uint32_t f, void *p) { size_t malloc_size(const void *); return malloc_size(p); }
C(div, uint64_t, int a, int b) { return (uint32_t)(a / b) | (uint64_t)(uint32_t)(a % b) << 32; }
/* math */
S1(exp2, double, double) S1(log2, double, double) S1(log1p, double, double) S1(expm1, double, double) S1(tgamma, double, double) S1(lgamma, double, double) S1(lgammaf, float, float) S1(erf, double, double) S1(erfc, double, double) S1(cbrt, double, double) S1(cbrtf, float, float) S1(acosh, double, double) S1(asinh, double, double) S1(atanh, double, double) S1(logb, double, double) S1(nearbyint, double, double) S1(rint, double, double) S1(truncf, float, float) S1(roundf, float, float)
C(lround, int32_t, double x) { return (int32_t)lround(x); }
C(lroundf, int32_t, float x) { return (int32_t)lroundf(x); }
C(lrint, int32_t, double x) { return (int32_t)lrint(x); }
C(lrintf, int32_t, float x) { return (int32_t)lrintf(x); }
C(llround, int64_t, double x) { return llround(x); }
C(modff, float, float x, float *i) { return modff(x, i); }
C(fmin, double, double a, double b) { return fmin(a, b); }
C(fmax, double, double a, double b) { return fmax(a, b); }
C(fminf, float, float a, float b) { return fminf(a, b); }
C(fmaxf, float, float a, float b) { return fmaxf(a, b); }
C(fma, double, double a, double b, double c) { return fma(a, b, c); }
C(fmaf, float, float a, float b, float c) { return fmaf(a, b, c); }
C(fdim, double, double a, double b) { return fdim(a, b); }
C(hypot, double, double a, double b) { return hypot(a, b); }
C(_hypot, double, double a, double b) { return hypot(a, b); }
C(_hypotf, float, float a, float b) { return hypotf(a, b); }
C(nextafter, double, double a, double b) { return nextafter(a, b); }
C(remainder, double, double a, double b) { return remainder(a, b); }
C(copysign, double, double a, double b) { return copysign(a, b); }
C(_copysign, double, double a, double b) { return copysign(a, b); }
C(scalbn, double, double a, int b) { return scalbn(a, b); }
C(scalbnf, float, float a, int b) { return scalbnf(a, b); }
static int cls(double x) { return isnan(x) ? 2 : isinf(x) ? 1 : x == 0 ? 0 : fpclassify(x) == FP_SUBNORMAL ? -2 : -1; }
C(_dclass, int, double x) { return cls(x); }
C(_fdclass, int, float x) { return isnan(x) ? 2 : isinf(x) ? 1 : x == 0 ? 0 : fpclassify(x) == FP_SUBNORMAL ? -2 : -1; }
C(_ldclass, int, double x) { return cls(x); }
C(_dtest, int, double *x) { return cls(*x); }
C(_fdtest, int, float *x) { return w_msvcrt__fdclass(*x); }
C(_ldtest, int, double *x) { return cls(*x); }
C(_dsign, int, double x) { return signbit(x) ? 0x8000 : 0; }
C(_fdsign, int, float x) { return signbit(x) ? 0x8000 : 0; }
C(_ldsign, int, double x) { return signbit(x) ? 0x8000 : 0; }
extern void w64_setjmp(void);
W64ADDR(msvcrt, __intrinsic_setjmp, w64_setjmp) W64ADDR(msvcrt, __intrinsic_setjmpex, w64_setjmp) W64ADDR(msvcrt, _setjmpex, w64_setjmp)

C(_Getdays, char *, void) { return strdup(":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday"); }
C(_Getmonths, char *, void) { return strdup(":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:Aug:August:Sep:September:Oct:October:Nov:November:Dec:December"); }
static uint16_t *wdup(const char *s) { size_t n = strlen(s); uint16_t *o = malloc(n * 2 + 2); for (size_t i = 0; i <= n; i++) o[i] = s[i]; return o; }
C(_W_Getdays, uint16_t *, void) { return wdup(":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday"); }
C(_W_Getmonths, uint16_t *, void) { return wdup(":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:Aug:August:Sep:September:Oct:October:Nov:November:Dec:December"); }
C(_Gettnames, void *, void) { return calloc(1, 4096); }
C(_W_Gettnames, void *, void) { return calloc(1, 4096); }
C(_Strftime, uint64_t, char *o, uint64_t n, const char *f, const struct tm *t, void *l) { struct tm k = {0}; memcpy(&k, t, 36); return strftime(o, n, f, &k); }
C(_Wcsftime, uint64_t, uint16_t *o, uint64_t n, const uint16_t *f, const struct tm *t, void *l) { return w_msvcrt_wcsftime(o, n, f, t); }
C(_mbsrchr, char *, const char *s, int c) { return strrchr(s, c); }
C(_wsystem, int, void *s) { return -1; }
C(_execv, int64_t, void *a, void *b) { return -1; }

#include <dirent.h>
#include <fnmatch.h>
typedef struct { DIR *d; char pat[256], dir[1024]; } ffind;
static int fnext(ffind *h, uint8_t *o, int i32, int wide) { struct dirent *e;
    while ((e = readdir(h->d))) { if (fnmatch(h->pat, e->d_name, FNM_CASEFOLD | FNM_NOESCAPE)) continue; char f[1300]; struct stat s; snprintf(f, sizeof f, "%s/%s", h->dir, e->d_name); if (stat(f, &s)) continue;
        uint32_t a = S_ISDIR(s.st_mode) ? 0x10 : 0x20; if (!(s.st_mode & 0222)) a |= 1; int64_t t[3] = {s.st_birthtime, s.st_atime, s.st_mtime}; memcpy(o, &a, 4); memcpy(o + 8, t, 24); uint64_t z = s.st_size; memcpy(o + 32, &z, i32 ? 4 : 8); uint8_t *q = o + (i32 ? 36 : 40);
        if (!wide) snprintf((char *)q, 260, "%s", e->d_name); else { void *w64_native_fn(const char *, const char *); ((WINAPI64 int (*)(uint32_t, uint32_t, const char *, int, void *, int))w64_native_fn("KERNEL32.dll", "MultiByteToWideChar"))(65001, 0, e->d_name, -1, q, 260); }
        return 0; }
    errno = ENOENT; return -1; }
static int64_t ffirst(const char *host, uint8_t *o, int i32, int wide) { ffind *h = calloc(1, sizeof *h); snprintf(h->dir, sizeof h->dir, "%s", host); char *b = strrchr(h->dir, '/'); if (b) { snprintf(h->pat, sizeof h->pat, "%s", b + 1); *b = 0; if (!h->dir[0]) strcpy(h->dir, "/"); } else { snprintf(h->pat, sizeof h->pat, "%s", h->dir); strcpy(h->dir, "."); } if (!strcmp(h->pat, "*.*")) strcpy(h->pat, "*");
    h->d = opendir(h->dir); if (!h->d) { free(h); errno = ENOENT; return -1; } if (fnext(h, o, i32, wide)) { closedir(h->d); free(h); errno = ENOENT; return -1; } return (int64_t)h; }
C(_findfirst64, int64_t, const char *p, void *o) { return ffirst(path(p), o, 0, 0); }
C(_findfirst64i32, int64_t, const char *p, void *o) { return ffirst(path(p), o, 1, 0); }
C(_wfindfirst64, int64_t, const uint16_t *p, void *o) { return ffirst(wpath(p), o, 0, 1); }
C(_wfindfirst64i32, int64_t, const uint16_t *p, void *o) { return ffirst(wpath(p), o, 1, 1); }
C(_findnext64, int, ffind *h, void *o) { return fnext(h, o, 0, 0); }
C(_findnext64i32, int, ffind *h, void *o) { return fnext(h, o, 1, 0); }
C(_wfindnext64, int, ffind *h, void *o) { return fnext(h, o, 0, 1); }
C(_wfindnext64i32, int, ffind *h, void *o) { return fnext(h, o, 1, 1); }
C(_findclose, int, ffind *h) { if ((int64_t)h == -1 || !h) return -1; closedir(h->d); free(h); return 0; }
C(_get_initial_wide_environment, uint16_t **, void) { return *w_msvcrt___p__wenviron(); }
static int g_nerr64 = 43; static const char *g_errs64[44];
C(__sys_nerr, int *, void) { return &g_nerr64; }
C(__sys_errlist, const char **, void) { if (!g_errs64[1]) for (int i = 0; i < 44; i++) g_errs64[i] = strdup(strerror(i)); return g_errs64; }

/* the locale (_l) forms take a locale the program made with _create_locale; there is one locale here, so each is the
   plain form. libc++ (Luanti) calls these for every ctype and collate facet. Wide classes use the full Unicode tables:
   a UTF-16 unit outside the surrogate range is the code point itself. */
static int iswalpha_(uint16_t c) { return iswalpha(c); } static int iswcntrl_(uint16_t c) { return iswcntrl(c); } static int iswdigit_(uint16_t c) { return c >= '0' && c <= '9'; }
static int iswlower_(uint16_t c) { return iswlower(c); } static int iswupper_(uint16_t c) { return iswupper(c); } static int iswprint_(uint16_t c) { return iswprint(c); }
static int iswpunct_(uint16_t c) { return iswpunct(c); } static int iswspace_(uint16_t c) { return iswspace(c); } static int iswxdigit_(uint16_t c) { return iswxdigit(c); } static int iswgraph_(uint16_t c) { return iswgraph(c); }
C(iswcntrl, int, uint16_t c) { return iswcntrl(c); }
C(iswlower, int, uint16_t c) { return iswlower(c); }
C(iswupper, int, uint16_t c) { return iswupper(c); }
C(iswprint, int, uint16_t c) { return iswprint(c); }
C(iswpunct, int, uint16_t c) { return iswpunct(c); }
C(iswgraph, int, uint16_t c) { return iswgraph(c); }
C(_iswalpha_l, int, uint16_t c, void *l) { return iswalpha_(c); }
C(_iswcntrl_l, int, uint16_t c, void *l) { return iswcntrl_(c); }
C(_iswdigit_l, int, uint16_t c, void *l) { return iswdigit_(c); }
C(_iswlower_l, int, uint16_t c, void *l) { return iswlower_(c); }
C(_iswupper_l, int, uint16_t c, void *l) { return iswupper_(c); }
C(_iswprint_l, int, uint16_t c, void *l) { return iswprint_(c); }
C(_iswpunct_l, int, uint16_t c, void *l) { return iswpunct_(c); }
C(_iswspace_l, int, uint16_t c, void *l) { return iswspace_(c); }
C(_iswxdigit_l, int, uint16_t c, void *l) { return iswxdigit_(c); }
C(_iswgraph_l, int, uint16_t c, void *l) { return iswgraph_(c); }
C(_iswctype_l, int, uint16_t c, int t, void *l) { return w_msvcrt_iswctype(c, t); }
C(_tolower_l, int, int c, void *l) { return c >= 0 && c < 128 ? tolower(c) : c; }
C(_toupper_l, int, int c, void *l) { return c >= 0 && c < 128 ? toupper(c) : c; }
C(_towlower_l, uint16_t, uint16_t c, void *l) { return c >= 0xd800 && c < 0xe000 ? c : (uint16_t)towlower(c); }
C(_towupper_l, uint16_t, uint16_t c, void *l) { return c >= 0xd800 && c < 0xe000 ? c : (uint16_t)towupper(c); }
C(_strcoll_l, int, const char *a, const char *b, void *l) { return strcmp(a, b); }
C(_stricoll, int, const char *a, const char *b) { return strcasecmp(a, b); }
C(_strxfrm_l, uint64_t, char *d, const char *s, uint64_t n, void *l) { uint64_t k = strlen(s); if (d && n) { uint64_t c = k < n ? k + 1 : n; memcpy(d, s, c); } return k; }
C(_wcscoll_l, int, const uint16_t *a, const uint16_t *b, void *l) { return w_msvcrt_wcscoll(a, b); }
C(_wcsxfrm_l, uint64_t, uint16_t *d, const uint16_t *s, uint64_t n, void *l) { return w_msvcrt_wcsxfrm(d, s, n); }
C(_strftime_l, uint64_t, char *o, uint64_t n, const char *f, const struct tm *t, void *l) { return w_msvcrt_strftime(o, n, f, t); }
C(_strtod_l, double, const char *s, char **e, void *l) { return strtod_l(s, e, LC_C_LOCALE); }   /* "C" decimals, as the program's own locale is "C" here */
C(_strtof_l, float, const char *s, char **e, void *l) { return strtof_l(s, e, LC_C_LOCALE); }
/* one byte per character, as wcrtomb above */
C(wcrtomb_s, int, uint64_t *r, char *o, uint64_t n, uint16_t c, void *st_) { if (o && n < 1) { if (r) *r = (uint64_t)-1; return 34; } if (o) *o = c < 256 ? (char)c : '?'; if (r) *r = 1; return 0; }
C(wcsncat_s, int, uint16_t *d, uint64_t n, const uint16_t *s, uint64_t c) {
    if (!d || !n) return 22; uint64_t k = 0; while (k < n && d[k]) k++; if (k == n) { *d = 0; return 22; }
    uint64_t i = 0; for (; s[i] && (c == (uint64_t)-1 || i < c); i++) { if (k + i + 1 >= n) { if (c == (uint64_t)-1) { d[n - 1] = 0; return 80; } *d = 0; return 34; } d[k + i] = s[i]; }   /* _TRUNCATE (-1): cut to fit, STRUNCATE */
    d[k + i] = 0; return 0; }
C(wcsncat, uint16_t *, uint16_t *d, const uint16_t *s, uint64_t c) { uint64_t k = 0; while (d[k]) k++; uint64_t i = 0; for (; i < c && s[i]; i++) d[k + i] = s[i]; d[k + i] = 0; return d; }
C(strncat_s, int, char *d, uint64_t n, const char *s, uint64_t c) {
    if (!d || !n) return 22; uint64_t k = strnlen(d, n); if (k == n) { *d = 0; return 22; }
    uint64_t i = 0; for (; s[i] && (c == (uint64_t)-1 || i < c); i++) { if (k + i + 1 >= n) { if (c == (uint64_t)-1) { d[n - 1] = 0; return 80; } *d = 0; return 34; } d[k + i] = s[i]; }
    d[k + i] = 0; return 0; }
C(labs, int32_t, int32_t v) { return v < 0 ? -v : v; }   /* long is 32-bit on Windows */
C(llabs, int64_t, int64_t v) { return v < 0 ? -v : v; }
C(nextafterf, float, float a, float b) { return nextafterf(a, b); }
C(_swab, void, const char *s, char *d, int n) { for (int i = 0; i + 1 < n; i += 2) { char t = s[i]; d[i] = s[i + 1]; d[i + 1] = t; } }
C(_atoi64, int64_t, const char *s) { return strtoll(s, 0, 10); }
C(__stdio_common_vfscanf, int, uint64_t opt, void *f, const char *fm, void *l, mva a) { return vscanx(F(f), 0, fm, a); }
C(fscanf, int, void *f, const char *fm, ...) { mva a; __builtin_ms_va_start(a, fm); int r = vscanx(F(f), 0, fm, a); __builtin_ms_va_end(a); return r; }
C(tmpfile, void *, void) { return Fo(tmpfile()); }
C(tmpfile_s, int, void **o) { FILE *f = tmpfile(); if (o) *o = f ? Fo(f) : 0; return f ? 0 : errno; }
/* no other programs run here: a pipe to a command fails as if the command could not start */
C(_popen, void *, const char *c, const char *m) { errno = ENOENT; return 0; }
C(_wpopen, void *, const uint16_t *c, const uint16_t *m) { errno = ENOENT; return 0; }
C(_pclose, int, void *f) { return -1; }
/* "nameXXXXXX": the X's become a unique suffix */
C(_mktemp_s, int, char *t, uint64_t n) { if (!t || strnlen(t, n) < 6 || strnlen(t, n) >= n) return 22; uint64_t k = strlen(t); if (strcmp(t + k - 6, "XXXXXX")) return 22;
    static int seq; for (int tries = 0; tries < 26; tries++) { snprintf(t + k - 6, 7, "%c%05d", 'a' + tries, (getpid() + seq++) % 100000); struct stat st; if (stat(path(t), &st)) return 0; } return 17; }
C(_mktemp, char *, char *t) { return w_msvcrt__mktemp_s(t, t ? strlen(t) + 1 : 0) ? 0 : t; }
/* drive, folder, name and extension of a Windows path; each part is optional */
static int splitp(const char *p, char *dr, uint64_t ndr, char *di, uint64_t ndi, char *fn, uint64_t nfn, char *ex, uint64_t nex) {
    if (!p) return 22; const char *q = p; char t[2048];
    #define PUT(o, n, a, b) do { if (o) { uint64_t L = (uint64_t)((b) - (a)); if (L >= (n)) { *(o) = 0; return 34; } memcpy(o, a, L); (o)[L] = 0; } } while (0)
    if (q[0] && q[1] == ':') { PUT(dr, ndr, q, q + 2); q += 2; } else PUT(dr, ndr, q, q);
    const char *sl = 0; for (const char *c = q; *c; c++) if (*c == '\\' || *c == '/') sl = c;
    const char *nm = sl ? sl + 1 : q; PUT(di, ndi, q, nm);
    const char *dot = strrchr(nm, '.'); if (!dot) dot = nm + strlen(nm);
    PUT(fn, nfn, nm, dot); PUT(ex, nex, dot, dot + strlen(dot)); (void)t;
    #undef PUT
    return 0; }
C(_splitpath_s, int, const char *p, char *dr, uint64_t ndr, char *di, uint64_t ndi, char *fn, uint64_t nfn, char *ex, uint64_t nex) { return splitp(p, dr, ndr, di, ndi, fn, nfn, ex, nex); }
C(_splitpath, void, const char *p, char *dr, char *di, char *fn, char *ex) { splitp(p, dr, 3, di, 256, fn, 256, ex, 256); }
/* a thrown C++ object's destructor, from the throw's own description (x64: ThrowInfo offsets are from the image base) */
C(__DestructExceptionObject, void, const uint64_t *rec) {
    if (!rec || (uint32_t)rec[0] != 0xe06d7363) return; const uint64_t *info = rec + 4;   /* code, flags | next, address | count, info[] */
    if (((uint32_t *)rec)[6] < 4 || !info[1] || !info[2]) return;
    uint32_t un = ((const uint32_t *)info[2])[1]; if (!un) return;
    ((WINAPI64 void (*)(void *))A64_FN((void *)(info[3] + un)))((void *)info[1]); }

/* ---------------- more of the C library that Qt 6 programs (Audacity, Flameshot) and OBS import */
/* the Visual C++ library's report of a bad argument: Windows ends the process here, so does this */
C(_invoke_watson, void, const uint16_t *e, const uint16_t *f, const uint16_t *file, uint32_t line, uintptr_t r) { const w64_mod *w64_mod_at(uint64_t), *m = w64_mod_at((uint64_t)__builtin_return_address(0));
    fprintf(stderr, "w64: invalid argument to a C library function (_invoke_watson) from %s+%#llx\n", m ? m->name : "?", m ? (unsigned long long)((uint64_t)__builtin_return_address(0) - m->base) : 0ull); fflush(0); abort(); }
/* rounding stays to-nearest (see _controlfp): a request for another mode fails, as the C standard allows */
C(fegetround, int, void) { return 0; }
C(fesetround, int, int r) { return r == 0 ? 0 : 1; }
C(_control87, uint32_t, uint32_t v, uint32_t m) { return (m & 0x300) && (v & 0x300) ? 0x9001f : w_msvcrt__controlfp(v, m); }
C(_controlfp_s, int, uint32_t *cur, uint32_t v, uint32_t m) { if (cur) *cur = 0x9001f; return (m & 0x300) && (v & 0x300) ? 22 : 0; }
C(_statusfp, uint32_t, void) { uint32_t m; STMXCSR(m); uint32_t o = m & 63; return (o & 1 ? 0x10 : 0) | (o & 4 ? 8 : 0) | (o & 8 ? 4 : 0) | (o & 16 ? 2 : 0) | (o & 32 ? 1 : 0); }
C(_resetstkoflw, int, void) { return 1; }
C(atoll, int64_t, const char *s) { return atoll(s); }
C(strtold, double, const char *s, char **e) { return strtod(s, e); }   /* long double is double on Windows */
C(log2l, double, double x) { return log2(x); } C(log1pl, double, double x) { return log1p(x); } C(expm1l, double, double x) { return expm1(x); } C(lgammal, double, double x) { return lgamma(x); }
C(rintf, float, float x) { return rintf(x); } C(nearbyintf, float, float x) { return nearbyintf(x); } C(llrintf, int64_t, float x) { return llrintf(x); }
C(ilogbf, int, float x) { return ilogbf(x); } C(coshf, float, float x) { return coshf(x); }
static char *wn_(const uint16_t *s, char *b, int n) { int i = 0; for (; s && s[i] && i < n - 1; i++) b[i] = s[i] < 128 ? (char)s[i] : '?'; b[i] = 0; return b; }
static uint16_t *wend_(const uint16_t *s, const char *b, const char *x) { return (uint16_t *)s + (x - b); }
C(_wcstoi64, int64_t, const uint16_t *s, uint16_t **e, int r) { char b[128], *x; int64_t v = strtoll(wn_(s, b, 128), &x, r); if (e) *e = wend_(s, b, x); return v; }
C(_wcstol_l, int32_t, const uint16_t *s, uint16_t **e, int r, void *l) { char b[128], *x; long v = strtol(wn_(s, b, 128), &x, r); if (v > INT32_MAX) v = INT32_MAX; if (v < INT32_MIN) v = INT32_MIN; if (e) *e = wend_(s, b, x); return (int32_t)v; }
C(_wcstoul_l, uint32_t, const uint16_t *s, uint16_t **e, int r, void *l) { char b[128], *x; unsigned long v = strtoul(wn_(s, b, 128), &x, r); if (v > UINT32_MAX) v = UINT32_MAX; if (e) *e = wend_(s, b, x); return (uint32_t)v; }
C(_wcstod_l, double, const uint16_t *s, uint16_t **e, void *l) { char b[256], *x; double v = strtod_l(wn_(s, b, 256), &x, LC_C_LOCALE); if (e) *e = wend_(s, b, x); return v; }
C(_wtol, int32_t, const uint16_t *s) { char b[128]; return (int32_t)strtol(wn_(s, b, 128), 0, 10); }
C(_itoa_s, int, int32_t v, char *o, size_t n, int r) { char t[40]; if (!o || n < 1 || r < 2 || r > 36) return 22; uint64_t u = r == 10 && v < 0 ? -(int64_t)v : (uint32_t)v; int k = 0; do { int d = (int)(u % r); t[k++] = d < 10 ? '0' + d : 'a' + d - 10; u /= r; } while (u); if (r == 10 && v < 0) t[k++] = '-'; if ((size_t)k + 1 > n) { o[0] = 0; return 34; } for (int i = 0; i < k; i++) o[i] = t[k - 1 - i]; o[k] = 0; return 0; }
C(_get_tzname, int, size_t *n, char *o, size_t cap, int i) { tzset(); const char *z = tzname[i ? 1 : 0]; size_t l = strlen(z) + 1; if (n) *n = l; if (o && cap) { if (l > cap) return 34; memcpy(o, z, l); } return 0; }
C(_timespec64_get, int, int64_t *ts, int base) { struct timespec t; if (base != 1 || clock_gettime(CLOCK_REALTIME, &t)) return 0; ts[0] = t.tv_sec; ts[1] = t.tv_nsec; return 1; }   /* struct _timespec64 { time64 seconds; long nanoseconds } */
C(_wperror, void, const uint16_t *s) { char b[512]; perror(s ? wn_(s, b, 512) : 0); }
C(_putws, int, const uint16_t *s) { char b[4096]; fputs(wn_(s, b, 4096), stdout); fputc('\n', stdout); return 0; }
C(_tempnam, char *, const char *d, const char *p) { char *r; asprintf(&r, "%s%sXXXXXX", w64_tmpdir(), p ? p : ""); int fd = mkstemp(r); if (fd < 0) { free(r); return 0; } close(fd); unlink(r); return r; }
/* multibyte strings are UTF-8 here: a byte-wise search is right for every ASCII character */
C(_mbschr, unsigned char *, const unsigned char *s, unsigned int c) { return (unsigned char *)strchr((const char *)s, (int)c); }
C(_mbsnbcmp, int, const unsigned char *a, const unsigned char *b, size_t n) { return strncmp((const char *)a, (const char *)b, n); }
C(_mbsnbcpy, unsigned char *, unsigned char *d, const unsigned char *s, size_t n) { return (unsigned char *)strncpy((char *)d, (const char *)s, n); }
/* the old msvcrt error-text table, a variable (VLC's libvlccore reads it by index up to _sys_nerr); filled before the
   program runs. Windows and macOS agree on the numbers 1-34, the ones it is read for. */
static const char *g_errlist[44];
__attribute__((constructor)) static void errlist_init(void) { for (int i = 0; i < 44; i++) g_errlist[i] = i ? strdup(strerror(i)) : "No error"; }
W64ADDR(msvcrt, _sys_errlist, g_errlist)
/* the slow halves of the old getc/putc macros (libvlc): the program's inline code has already counted the buffer
   down, so the stream's count is put back before the real read or write (a macOS FILE starts with the same pointer
   and read count that msvcrt's _ptr and _cnt sit on) */
C(_filbuf, int, void *p) { FILE *f = F(p); if (f == p && f->_r < 0) f->_r = 0; return fgetc(f); }
C(_flsbuf, int, int c, void *p) { FILE *f = F(p); if (f == p && f->_r < 0) f->_r = 0; return fputc(c, f); }
