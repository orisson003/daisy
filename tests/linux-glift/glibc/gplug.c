/* the library tests/linux-glift/glibc/gprog.c opens with dlopen */
#include <stdio.h>
static char name[32];
__attribute__((constructor)) static void init(void) { snprintf(name, sizeof name, "plug-%d", 7); }
long plug_square(long x) { return x * x; }
const char *plug_name(void) { return name; }
