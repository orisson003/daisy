/* Windows paths for a .NET program (DAISY_MANAGED). The program runs its Windows code, so it builds and checks paths
   the Windows way: "C:\daisy\..." is its own folder (as for every DAISY program) and any other "C:\path" is the Mac's
   /path (C:\Library\Fonts = /Library/Fonts), the scheme of DAISY's Windows layer. .NET's own file functions are the Mac's, so the translation happens where every file
   operation of the program passes: .NET's System.Native path functions. Each one here translates its path and calls
   .NET's own, renamed in daisynet's private copy of libSystem.Native ("_SystemNative_Open" -> "_$ystemNative_Open").
   A Mac path passes unchanged; so does a path .NET put together from the Mac's current folder and a Windows path
   ("/tmp/C:\daisy\x" -> the part from "C:\"). */
#ifdef DAISY_MANAGED
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <mach-o/dyld.h>

static const char *exedir(void) {   /* C:\daisy: W64_ROOT (managed.c sets it), else the executable's folder */
    static char d[1024]; if (!d[0]) { const char *r = getenv("W64_ROOT"); char e[1024]; uint32_t n = sizeof e;
        if (r && realpath(r, d)) {} else if (!_NSGetExecutablePath(e, &n) && realpath(e, d)) { char *q = strrchr(d, '/'); if (q) *q = 0; } else snprintf(d, sizeof d, "."); }
    return d; }
static int drive_at(const char *s) { return isalpha((unsigned char)s[0]) && s[1] == ':' && (s[2] == '\\' || s[2] == '/' || !s[2]); }

/* the Windows form of a path, or the path itself; o has room for n bytes */
const char *w64_netpath(const char *p, char *o, size_t n) {
    if (!p || !o || n < 8) return p;
    const char *s = p;
    if (!strncmp(s, "\\\\?\\", 4) || !strncmp(s, "\\\\.\\", 4)) s += 4;
    /* a Windows path .NET appended to the Mac's current folder: the last "/X:\" or "/X:/" starts the real one */
    for (const char *q = s; *q; q++) if (*q == '/' && drive_at(q + 1)) s = q + 1;
    int win = drive_at(s); if (!win && !strchr(s, '\\')) return p;
    size_t k = 0;
    if (win) {
        char dl = (char)toupper((unsigned char)s[0]); const char *r = s + 2;
        if (dl == 'C' && !strncasecmp(r, "\\daisy", 6) && (!r[6] || r[6] == '\\' || r[6] == '/')) { k = (size_t)snprintf(o, n, "%s", exedir()); r += 6; }
        else k = 0;   /* any other drive path is the Mac path after the drive, as in DAISY's Windows layer (k32.c hpath) */
        if (k >= n) return p;
        if (!*r) { if (!k) o[k++] = '/'; o[k] = 0; return o; }
        s = r;
    }
    for (; *s && k + 1 < n; s++) { char c = *s == '\\' ? '/' : *s; if (c == '/' && k && o[k - 1] == '/') continue; o[k++] = c; }
    o[k] = 0; return o;
}

/* the Windows form handed back to the program: its own folder as C:\daisy, everything else as C:\<Mac path> */
const char *w64_winpath(const char *m, char *o, size_t n) {
    if (!m || m[0] != '/') return m;
    const char *d = exedir(); size_t dl = strlen(d), k;
    if (!strncmp(m, d, dl) && (m[dl] == '/' || !m[dl])) { k = (size_t)snprintf(o, n, "C:\\daisy%s", m + dl); }
    else k = (size_t)snprintf(o, n, "C:%s", m);
    if (k >= n) return m;
    for (char *q = o; *q; q++) if (*q == '/') *q = '\\';
    return o;
}

#define REAL(r, name, ...) extern r name##_r(__VA_ARGS__) __asm__("_$ystemNative_" #name)
#define P(x) char x##b[2048]; const char *x##t = w64_netpath(x, x##b, sizeof x##b)
REAL(intptr_t, Open, const char *, int32_t, int32_t);
intptr_t SystemNative_Open(const char *p, int32_t f, int32_t m) { P(p); return Open_r(pt, f, m); }
REAL(int32_t, Stat, const char *, void *);
int32_t SystemNative_Stat(const char *p, void *o) { P(p); return Stat_r(pt, o); }
REAL(int32_t, LStat, const char *, void *);
int32_t SystemNative_LStat(const char *p, void *o) { P(p); return LStat_r(pt, o); }
REAL(int32_t, Access, const char *, int32_t);
int32_t SystemNative_Access(const char *p, int32_t m) { P(p); return Access_r(pt, m); }
REAL(int32_t, ChDir, const char *);
int32_t SystemNative_ChDir(const char *p) { P(p); return ChDir_r(pt); }
REAL(int32_t, ChMod, const char *, int32_t);
int32_t SystemNative_ChMod(const char *p, int32_t m) { P(p); return ChMod_r(pt, m); }
REAL(int32_t, LChflags, const char *, uint32_t);
int32_t SystemNative_LChflags(const char *p, uint32_t f) { P(p); return LChflags_r(pt, f); }
REAL(int32_t, Link, const char *, const char *);
int32_t SystemNative_Link(const char *a, const char *b) { P(a); P(b); return Link_r(at, bt); }
REAL(int32_t, SymLink, const char *, const char *);
int32_t SystemNative_SymLink(const char *a, const char *b) { P(a); P(b); return SymLink_r(at, bt); }
REAL(int32_t, MkDir, const char *, int32_t);
int32_t SystemNative_MkDir(const char *p, int32_t m) { P(p); return MkDir_r(pt, m); }
REAL(intptr_t, OpenDir, const char *);
intptr_t SystemNative_OpenDir(const char *p) { P(p); return OpenDir_r(pt); }
REAL(int32_t, ReadLink, const char *, char *, int32_t);
int32_t SystemNative_ReadLink(const char *p, char *b, int32_t n) { P(p); return ReadLink_r(pt, b, n); }
REAL(char *, RealPath, const char *);
char *SystemNative_RealPath(const char *p) { P(p); return RealPath_r(pt); }
REAL(int32_t, Rename, const char *, const char *);
int32_t SystemNative_Rename(const char *a, const char *b) { P(a); P(b); return Rename_r(at, bt); }
REAL(int32_t, RmDir, const char *);
int32_t SystemNative_RmDir(const char *p) { P(p); return RmDir_r(pt); }
REAL(int32_t, Unlink, const char *);
int32_t SystemNative_Unlink(const char *p) { P(p); return Unlink_r(pt); }
REAL(int32_t, UTimensat, const char *, void *);
int32_t SystemNative_UTimensat(const char *p, void *t) { P(p); return UTimensat_r(pt, t); }
REAL(int32_t, GetSpaceInfoForMountPoint, const char *, void *);
int32_t SystemNative_GetSpaceInfoForMountPoint(const char *p, void *o) { P(p); return GetSpaceInfoForMountPoint_r(pt, o); }
REAL(int32_t, GetFormatInfoForMountPoint, const char *, char *, int32_t, int64_t *);
int32_t SystemNative_GetFormatInfoForMountPoint(const char *p, char *b, int32_t n, int64_t *t) { P(p); return GetFormatInfoForMountPoint_r(pt, b, n, t); }

/* The last error. A Windows function DAISY implements keeps it where Windows does (the thread's TEB); .NET on the Mac
   reads a P/Invoke's last error from errno (Marshal.GetLastSystemError -> SystemNative_GetErrNo), so the Windows
   framework parts (WindowsIdentity looks for ERROR_NO_TOKEN) read 0. Both are cleared before a call; after it, a
   Windows error wins, otherwise errno (the System.Native functions .NET itself calls set only errno). */
REAL(int32_t, GetErrNo, void); REAL(void, SetErrNo, int32_t);
uint8_t *w64_teb(void);
int32_t SystemNative_GetErrNo(void) { uint32_t w = *(uint32_t *)(w64_teb() + 0x68); return w ? (int32_t)w : GetErrNo_r(); }
void SystemNative_SetErrNo(int32_t e) { *(uint32_t *)(w64_teb() + 0x68) = (uint32_t)e; SetErrNo_r(e); }
#endif
