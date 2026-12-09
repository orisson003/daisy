/* tests/mac64/rt: the Java test app's launcher (as jpackage's does): the bundled runtime's libjvm from
   Contents/runtime, a VM with Contents/app on its class and library paths, Hello.main through JNI (the A forms:
   no variadic calls) */
#include <dlfcn.h>
#include <jni.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    char exe[2048], c[2048], lib[2300], cp[2300], lp[2300]; uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n)) return 2;
    strcpy(c, exe); for (int i = 0; i < 2; i++) *strrchr(c, '/') = 0;   /* .../Contents */
    snprintf(lib, sizeof lib, "%s/runtime/Contents/Home/lib/server/libjvm.dylib", c);
    void *h = dlopen(lib, RTLD_NOW);
    if (!h) { fprintf(stderr, "launcher: %s\n", dlerror()); return 3; }
    jint (*create)(JavaVM **, void **, void *) = (jint (*)(JavaVM **, void **, void *))dlsym(h, "JNI_CreateJavaVM");
    snprintf(cp, sizeof cp, "-Djava.class.path=%s/app", c); snprintf(lp, sizeof lp, "-Djava.library.path=%s/app", c);
    JavaVMOption o[3] = {{cp, 0}, {lp, 0}, {"-Xss2m", 0}};
    JavaVMInitArgs va = {JNI_VERSION_1_8, 3, o, JNI_FALSE};
    JavaVM *vm; JNIEnv *e;
    if (!create || create(&vm, (void **)&e, &va) != JNI_OK) { fprintf(stderr, "launcher: no VM\n"); return 4; }
    jclass k = (*e)->FindClass(e, "Hello");
    jmethodID m = k ? (*e)->GetStaticMethodID(e, k, "main", "([Ljava/lang/String;)V") : 0;
    if (!m) { (*e)->ExceptionDescribe(e); return 5; }
    jvalue av[1]; av[0].l = (*e)->NewObjectArray(e, 0, (*e)->FindClass(e, "java/lang/String"), 0);
    (*e)->CallStaticVoidMethodA(e, k, m, av);
    int bad = (*e)->ExceptionCheck(e); if (bad) (*e)->ExceptionDescribe(e);
    (*vm)->DestroyJavaVM(vm);
    return bad ? 6 : 0;
}
