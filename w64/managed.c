/* The start of a .NET program compiled ahead of time (tools/daisynet.py). Built only with DAISY_MANAGED. */
#ifdef DAISY_MANAGED
#include "w64.h"
#include <string.h>
/* the program has no Windows image in memory: GetModuleHandle(NULL) answers with this stand-in, whose headers say
   PE, 64-bit, no sections, so code that reads the instance handle's headers finds a well-formed one */
static uint8_t g_image[4096] __attribute__((aligned(4096)));
static struct { w64_mod m; char name[260]; } g_mod;
extern const char *daisy_net_exe;          /* the program's Windows file name, written by daisynet.py */
/* the program's own folder below C:\daisy when the game keeps files above it (bin\Game.exe beside ..\Content), "" else */
extern const char *daisy_net_sub;
int __managed__Main(int argc, char **argv);
#if defined(__aarch64__)
/* Structured exception handling and the missing-import table serve a Windows program's own machine code (seh.s on
   x86-64, a64glue.c for lifted arm64). A .NET program has none: these only satisfy the link, and say so if reached. */
#include <stdio.h>
#include <stdlib.h>
uint8_t w64_missing_tab[16 * 4096];
static void never(const char *n) { fprintf(stderr, "w64: %s runs a Windows program's own code; a .NET program does not reach it\n", n); abort(); }
void w64_RtlCaptureContext(void) { never("RtlCaptureContext"); } void w64_RaiseException(void) { never("RaiseException"); }
void w64_RtlUnwindEx(void) { never("RtlUnwindEx"); } void w64_restore(void) { never("SEH restore"); } void w64_call_handler(void) { never("SEH handler call"); }
void w64_tramp_ret(void) { never("SEH trampoline"); } int w64_setjmp(void) { never("setjmp"); return 0; } void w64_longjmp(void) { never("longjmp"); }
void w64_fault_entry(void) { never("fault entry"); }
#endif
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <mach-o/dyld.h>
const char *w64_winpath(const char *m, char *o, size_t n);
/* The program's folder (C:\daisy), as for a native DAISY program: an installed app names it in
   Contents/Resources/daisy-root and the program's files are in its "data" folder; run outside an app, the folder of
   the executable. The program starts in it, as a program started from Explorer starts in its own folder. */
static void root(void) {
    char p[2048], r[2048]; uint32_t n = sizeof p; char *a;
    if (getenv("W64_ROOT") || _NSGetExecutablePath(p, &n) || !realpath(p, r)) return;
    if ((a = strstr(r, ".app/Contents/MacOS/"))) {
        char rf[2200], line[1500] = ""; snprintf(rf, sizeof rf, "%.*s.app/Contents/Resources/daisy-root", (int)(a - r), r);
        FILE *f = fopen(rf, "r"); if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); } line[strcspn(line, "\n")] = 0;
        if (line[0]) { snprintf(p, sizeof p, "%s/data", line); setenv("W64_ROOT", p, 1); return; }
        *a = 0; char *s = strrchr(r, '/'); if (s) { strcpy(s, "/data"); setenv("W64_ROOT", r, 1); } return; }
    char *s = strrchr(r, '/'); if (s) { *s = 0; setenv("W64_ROOT", r, 1); }
}
int main(int argc, char **argv) {
    root();
    if (daisy_net_sub[0] && !getenv("W64_SUB")) setenv("W64_SUB", daisy_net_sub, 1);
    if (getenv("W64_ROOT")) {   /* it starts in its own folder, as from Explorer: C:\daisy\<sub> */
        char d[2300]; const char *sub = getenv("W64_SUB");
        snprintf(d, sizeof d, "%s%s%s", getenv("W64_ROOT"), sub && *sub ? "/" : "", sub ? sub : "");
        if (chdir(d)) chdir(getenv("W64_ROOT"));
    }
    /* a file the Mac hands the program (a document dropped on it) arrives as a Windows path */
    for (int i = 1; i < argc; i++) { struct stat st; char b[2100]; if (argv[i][0] == '/' && !stat(argv[i], &st)) { const char *w = w64_winpath(argv[i], b, sizeof b); if (w != argv[i]) argv[i] = strdup(w); } }
    g_image[0] = 'M'; g_image[1] = 'Z'; *(uint32_t *)(g_image + 0x3c) = 0x80; memcpy(g_image + 0x80, "PE\0\0", 4);
    *(uint16_t *)(g_image + 0x84) = 0x8664; *(uint16_t *)(g_image + 0x94) = 0xf0; *(uint16_t *)(g_image + 0x98) = 0x20b;
    g_mod.m.base = (uint64_t)g_image; g_mod.m.size = sizeof g_image;
    strncpy(g_mod.name, daisy_net_exe, sizeof g_mod.name - 1);
    void w64_prepare(const w64_mod *m, int argc, char **argv);   /* loader.c */
    w64_init(); w64_prepare(&g_mod.m, argc, argv);
    return __managed__Main(argc, argv);
}
#endif
