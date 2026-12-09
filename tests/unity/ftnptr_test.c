/* Marshal's function pointers between the scripts and Windows code: the hooks the bridge gives the runtime (Mono patch
   09), from tools/unity_gen.py's thunks for a census with one script delegate type. x86_64 only (the Windows side is
   real ms_abi code); ftnptr_test.sh generates and builds it. Arms:
     GetFunctionPointerForDelegate: the Mac wrapper becomes an entry Windows code calls with its own convention
     the same wrapper twice gives the same entry (no pool slot per call)
     GetDelegateForFunctionPointer on that entry gives back the Mac wrapper (a round trip ends where it started)
     GetDelegateForFunctionPointer on a Windows function gives an entry the runtime calls with the Mac convention
     negative: a framework delegate type is not converted (its pointers go to Mac libraries) */
#include <stdint.h>
#include <stdio.h>
const void *unity_ftnptr_to_native(const char *type, const void *mac), *unity_ftnptr_from_native(const char *type, const void *fn);
static uint64_t mac_cb(uint64_t a, uint64_t b) { return a * 10 + b; }
__attribute__((ms_abi)) static uint64_t win_fn(uint64_t a, uint64_t b) { return a - b; }
static int failed;
static void arm(const char *n, int ok, long got) { printf("%s %s (got %#lx)\n", ok ? "ok  " : "FAIL", n, got); failed += !ok; }
int main(void) {
    const void *w = unity_ftnptr_to_native("Game.Native+Callback", (const void *)mac_cb);
    uint64_t r = ((__attribute__((ms_abi)) uint64_t (*)(uint64_t, uint64_t))w)(3, 4);
    arm("GetFunctionPointerForDelegate: Windows code calls the entry with its own convention", w != (const void *)mac_cb && r == 34, (long)r);
    arm("the same wrapper twice gives the same entry", unity_ftnptr_to_native("Game.Native+Callback", (const void *)mac_cb) == w, 0);
    arm("GetDelegateForFunctionPointer on that entry gives back the Mac wrapper", unity_ftnptr_from_native("Game.Native+Callback", w) == (const void *)mac_cb, 0);
    const void *m = unity_ftnptr_from_native("Game.Native+Callback", (const void *)win_fn);
    uint64_t r2 = m ? ((uint64_t (*)(uint64_t, uint64_t))m)(9, 4) : 0;
    arm("a Windows function becomes an entry the runtime calls with the Mac convention", m != (const void *)win_fn && r2 == 5, (long)r2);
    arm("negative: a framework delegate type is left alone", unity_ftnptr_to_native("System.Action", (const void *)mac_cb) == (const void *)mac_cb &&
        unity_ftnptr_from_native("System.Action", (const void *)win_fn) == (const void *)win_fn, 0);
    printf("%d failed\n", failed); return failed != 0; }
