/* A CEF helper bundle's program (tools/cefgen.py): Chromium on the Mac starts its subprocesses (renderer, GPU,
   plug-in, utility) from "<App> Helper*.app" bundles inside the app's Frameworks. The program that knows how to be a
   subprocess is the converted program itself (its own WinMain calls cef_execute_process, answered by the CEF bridge),
   so this runs it with the same arguments. MAIN_EXE is the app's program name, set when it is compiled. */
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <mach-o/dyld.h>
#ifndef MAIN_EXE
#error MAIN_EXE: the app's program name
#endif
int main(int argc, char **argv) {
    (void)argc;
    char me[PATH_MAX]; uint32_t n = sizeof me;
    if (_NSGetExecutablePath(me, &n)) return 70;
    /* <App>.app/Contents/Frameworks/<App> Helper (X).app/Contents/MacOS/<App> Helper (X): five folders up is Contents */
    char *p = me;
    for (int k = 0; k < 5; k++) { char *s = strrchr(p, '/'); if (!s) return 70; *s = 0; }
    char main_exe[PATH_MAX]; snprintf(main_exe, sizeof main_exe, "%s/MacOS/%s", me, MAIN_EXE);
    argv[0] = main_exe;
    execv(main_exe, argv);
    perror("CEF helper: the app's program");
    return 70;
}
