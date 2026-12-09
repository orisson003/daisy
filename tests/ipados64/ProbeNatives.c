/* Minimal w64 native exports for DaisyProbe64 (thunked via tools/a64thunks.py). */
#include "w64.h"
#include <unistd.h>

W64(kernel32, ProbeAdd64, uint64_t, uint64_t a, uint64_t b) {
    return (a + b) * 3ull;
}

W64(kernel32, GetCurrentProcessId, uint32_t, void) {
    return (uint32_t)getpid();
}

/* w64/loader.c calls this when a program thread ends; the probe links no w64/k32.c, so there is no thread table to update. */
void w64_k32_thread_end(void) {}
