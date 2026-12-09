/* dlopen in a glibc program (docs/LINUX.md 2a): libplug.so sits in the package and is named only in this program's
   strings, so the build adds it to the build set; ld.so's dlopen then opens, maps (the layer gives the placed copy),
   relocates and initialises it, dlsym finds plug_add, and the call runs the plugin's lifted code. A library that is not
   in the package must fail as missing, with ld.so's own message. BAD on a wrong value; last line "done", status 42. */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    printf("argc %d, %s\n", argc, argc > 1 ? argv[1] : "-");
    void *h = dlopen("libplug.so", RTLD_NOW);
    if (!h) { printf("BAD dlopen: %s\n", dlerror()); return 1; }
    int (*add)(int, int) = (int (*)(int, int))dlsym(h, "plug_add");
    if (!add) { printf("BAD dlsym: %s\n", dlerror()); return 1; }
    int r = add(30, 5);
    if (r != 42) printf("BAD plug_add gave %d\n", r);
    printf("plugin ok, %d\n", r);
    if (dlclose(h)) printf("BAD dlclose\n");
    void *no = dlopen("libnotinpackage.so", RTLD_NOW);
    const char *e = no ? "" : dlerror();
    if (no || !strstr(e, "libnotinpackage.so: cannot open shared object file")) printf("BAD missing library: %p %s\n", no, e);
    printf("missing library refused: %s\n", e);
    printf("done\n");
    return 42;
}
