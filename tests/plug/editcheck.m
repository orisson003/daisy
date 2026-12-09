/* editcheck <bundle.vst> [out.png]: a converted VST 2 plug-in's editor draws its interface.

   Opens the editor (effEditOpen) inside a window's view the way a Mac host does, idles it for two seconds
   (effEditIdle, as hosts do ~30 times a second), then renders the view offscreen (cacheDisplayInRect: no screen
   capture) and counts its colours. Passes when the editor reports a size and draws more than a flat fill
   (at least 8 colours). The picture is written to out.png when given.
   Build: clang -fobjc-arc -O1 tests/plug/editcheck.m -framework Cocoa -o editcheck */
#import <Cocoa/Cocoa.h>
#include <dlfcn.h>

typedef struct AEffect AEffect;
typedef intptr_t (*amc)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
struct AEffect {
    int32_t magic; intptr_t (*dispatcher)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
    void *process, *setParameter, *getParameter; int32_t numPrograms, numParams, numInputs, numOutputs, flags;
    intptr_t resvd1, resvd2; int32_t initialDelay, realQualities, offQualities; float ioRatio; void *object, *user;
    int32_t uniqueID, version; void *processReplacing, *processDoubleReplacing; char future[56];
};
typedef struct { int16_t top, left, bottom, right; } ERect;
static intptr_t master(AEffect *e, int32_t op, int32_t idx, intptr_t v, void *p, float o) { return op == 1 ? 2400 : 0; }

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: editcheck <bundle.vst> [out.png]\n"); return 2; }
        [NSApplication sharedApplication]; [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSString *b = @(argv[1]); NSString *bin = [[b stringByAppendingPathComponent:@"Contents/MacOS"] stringByAppendingPathComponent:[[b lastPathComponent] stringByDeletingPathExtension]];
        void *h = dlopen(bin.fileSystemRepresentation, RTLD_NOW); if (!h) { printf("FAIL edit: %s\n", dlerror()); return 1; }
        AEffect *(*entry)(amc) = (AEffect *(*)(amc))dlsym(h, "VSTPluginMain"); AEffect *e = entry ? entry(master) : NULL;
        if (!e) { printf("FAIL edit: no AEffect\n"); return 1; }
        /* exit 3: the plug-in has no editor of its own (Airwindows and mda plug-ins draw none; a Linux plug-in's editor is
           off by design, linux/plug/lxplug.c): nothing to check, which is not a failure; the host shows its own controls */
        if (!(e->flags & 1)) { printf("NONE edit: the plug-in has no editor of its own\n"); return 3; }
        e->dispatcher(e, 0, 0, 0, NULL, 0); e->dispatcher(e, 10, 0, 0, NULL, 48000); e->dispatcher(e, 11, 0, 512, NULL, 0);
        ERect *r = NULL; e->dispatcher(e, 13, 0, 0, &r, 0);
        int w = r ? r->right - r->left : 0, hgt = r ? r->bottom - r->top : 0;
        if (w <= 0 || hgt <= 0) { printf("FAIL edit: no editor size\n"); return 1; }
        NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(-4000, -4000, w, hgt) styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        NSView *v = win.contentView; [win orderBack:nil];
        e->dispatcher(e, 14, 0, 0, (__bridge void *)v, 0);
        for (int i = 0; i < 60; i++) { e->dispatcher(e, 19, 0, 0, NULL, 0); [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.033]]; }
        NSBitmapImageRep *rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds]; [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
        NSMutableSet *cols = [NSMutableSet set];
        for (NSInteger y = 0; y < rep.pixelsHigh && cols.count < 4096; y += 2) for (NSInteger x = 0; x < rep.pixelsWide; x += 2) {
            NSUInteger px[4] = {0}; [rep getPixel:px atX:x y:y]; [cols addObject:@((px[0] << 16) | (px[1] << 8) | px[2])];
        }
        if (argc > 2) [[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:@(argv[2]) atomically:YES];
        e->dispatcher(e, 15, 0, 0, NULL, 0); e->dispatcher(e, 1, 0, 0, NULL, 0);
        BOOL ok = cols.count >= 8;
        printf("editor %dx%d, %lu colours\n%s edit %s\n", w, hgt, (unsigned long)cols.count, ok ? "PASS" : "FAIL", argv[1]);
        return !ok;
    }
}
