/* tests/mac64 l1 (batch 3): a program with a library of its own (@rpath) and a plug-in bundle: calls across the images,
   the library's data and thread-local variable, its class subclassed here, an exception thrown in the library and
   caught here, a callback from the library into the program, dlopen/dlsym of the plug-in, NSBundle's principal class */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <pthread.h>
extern int l1_counter;
extern __thread int l1_tls;
int l1_add(int, int); int l1_tls_bump(void); int l1_apply(int (*)(int), int); void l1_throw(const char *);
@interface L1Thing : NSObject
@property int value;
- (NSString *)describe;
@end
@interface Mine : L1Thing
@end
@interface NSObject (L1Greet)
- (NSString *)greet;
@end
@implementation Mine
- (NSString *)describe { return [@"mine: " stringByAppendingString:[super describe]]; }
@end
static int sq(int v) { return v * v; }
static void *thr(void *a) { (void)a; l1_tls_bump(); return (void *)(long)l1_tls_bump(); }
int main(void) {
    @autoreleasepool {
        printf("add %d %d counter %d\n", l1_add(1, 2), l1_add(3, 4), l1_counter);
        pthread_t t; void *r; pthread_create(&t, 0, thr, 0); pthread_join(t, &r);
        printf("tls main %d thread %ld main after %d\n", l1_tls, (long)r, l1_tls_bump());
        printf("apply %d\n", l1_apply(sq, 5));
        Mine *m = [Mine new]; m.value = 3; printf("%s\n", m.describe.UTF8String);
        @try { l1_throw("deep"); } @catch (NSException *e) { printf("caught %s: %s\n", e.name.UTF8String, e.reason.UTF8String); }
        char exe[2048]; uint32_t n = sizeof exe; _NSGetExecutablePath(exe, &n); *strrchr(exe, '/') = 0;
        NSString *bp = [[NSString stringWithUTF8String:exe] stringByAppendingPathComponent:@"Plug.bundle"];
        void *h = dlopen([bp stringByAppendingPathComponent:@"Contents/MacOS/Plug"].fileSystemRepresentation, RTLD_NOW);
        int (*pf)(int) = h ? (int (*)(int))dlsym(h, "plug_fn") : 0;
        printf("dlopen %s plug_fn %d missing %s\n", h ? "ok" : "failed", pf ? pf(4) : -1, h && dlsym(h, "nothing_here") ? "found" : "absent");
        NSBundle *b = [NSBundle bundleWithPath:bp];
        Class pc = [b principalClass];
        printf("bundle loaded %d class %s\n", (int)b.isLoaded, pc ? class_getName(pc) : "nil");
        if (pc) printf("%s\n", [(NSObject *)[pc new] greet].UTF8String);
        printf("done\n");
    }
    return 0;
}
