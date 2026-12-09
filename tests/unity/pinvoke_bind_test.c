/* The scripts' P/Invoke thunks into Windows DLLs (tools/unity_gen.py thunks_c), x86_64 (the Windows side is real
   ms_abi code); pinvoke_bind_test.sh generates and builds it. Arms:
     a module named with .dll, in any case, finds its thunk (the class library names kernel32.dll; the key used to be
     compared before it was ended, so the stack's garbage decided)
     ... and without .dll
     a Windows function's last error reaches errno after the thunk (where the runtime's wrapper reads it for
       Marshal.GetLastWin32Error)
     negative: an entry the build never saw has no thunk */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
static uint8_t teb[0x100];
uint8_t *w64_teb(void) { return teb; }
const void *unity_pinvoke_bind(const char *module, const char *entry, const void *target);
__attribute__((ms_abi)) static uint64_t fake(uint64_t a, uint64_t b, uint64_t c) { *(uint32_t *)(teb + 0x68) = 3; return 0; }   /* ERROR_PATH_NOT_FOUND */
static int failed;
static void arm(const char *n, int ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", n); failed += !ok; }
int main(void) {
    char junk[512]; memset(junk, 'x', sizeof junk); __asm__ volatile("" :: "r"(junk) : "memory");   /* stack not zero */
    const void *a = unity_pinvoke_bind("kernel32.dll", "GetFileAttributesExW", (const void *)fake);
    const void *b = unity_pinvoke_bind("KERNEL32.DLL", "GetFileAttributesExW", (const void *)fake);
    const void *c = unity_pinvoke_bind("kernel32", "GetFileAttributesExW", (const void *)fake);
    arm("kernel32.dll and KERNEL32.DLL find the thunk", a && a == b);
    arm("... and kernel32 without .dll", c == a);
    errno = 0; uint64_t r = a ? ((uint64_t (*)(uint64_t, uint64_t, uint64_t))a)(1, 0, 2) : 1;
    arm("a Windows function's last error reaches errno after the thunk", r == 0 && errno == 3);
    arm("negative: an entry the build never saw has no thunk", !unity_pinvoke_bind("kernel32.dll", "GetTickCount", (const void *)fake));
    printf("%d failed\n", failed); return failed != 0; }
