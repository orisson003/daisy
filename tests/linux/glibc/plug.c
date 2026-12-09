/* the plugin tests/linux/glibc/dlprog.c opens with dlopen: a constructor, its own data, a call into libc */
#include <stdio.h>
static int ready;
__attribute__((constructor)) static void init(void) { ready = 7; }
int plug_add(int a, int b) { printf("plug_add(%d, %d) in the plugin\n", a, b); return a + b + ready; }
