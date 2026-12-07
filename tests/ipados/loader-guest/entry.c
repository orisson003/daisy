#include <windows.h>

/* Volatile forces a read from the .data section mapped from the PE file. */
static volatile DWORD initial = 0x1234;
void entry(void) {
    SetLastError(initial);
    SetLastError(GetLastError() + 1);
}
