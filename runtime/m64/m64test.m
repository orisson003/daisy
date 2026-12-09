/* m64: DAISY's own test runs drive a rewritten Mac app from inside its process (docs/MAC64.md, tests/mac64), as
   W64_TEST_KEYS does for Windows programs and DAISY_X11_TEST for Linux ones: through the app's own NSApplication, so no
   Accessibility permission is needed and nothing outside the app is touched. Unset, nothing runs.

   M64_TEST="<ms>:<step>|<step>|..." (steps are separated by "|": menu titles hold commas). After <ms>, each step runs
   on the main thread (the app's run loop serves it in every mode, a modal alert's included), then the next after a
   short pause. Each prints one line "m64: test ..." to stderr, which is what a test reads:
     a<title>       click the button with that title in any visible window (an alert's, a sheet's, a panel's)
     m<title>       choose the menu item with that title from the main menu (any depth; "..." and an ellipsis agree)
     k<text>        type it into the key window; ^<c> with Command
     c<x>/<y>       click at those points in the key window's content (from its top left)
     W<text>        wait (up to 30 s) for a visible window whose title contains it: "found" or "missing"
     l              list the visible windows: title and size
     v<keypath>     the app delegate's value at that key path (KVC, instance variables included), on one line
     o<path>        open a file as the Finder would (the delegate's application:openFiles:, else openFile:)
     #<path>        a PNG of the key (else main, else largest) window's content
     w<ms>          wait
     q              quit as Quit in the menu does (NSApp terminate:) */
#import <Cocoa/Cocoa.h>
#include "m64.h"
#include <dlfcn.h>
#include <objc/runtime.h>
#include <pthread.h>

/* AppKit by name at run time, never by link: this file is in every program's runtime, and a command-line program does
   not link AppKit (a class reference here, [NSButton class], made every such link fail with _OBJC_CLASS_$_NSButton
   undefined). The driver loads AppKit itself when M64_TEST is set (m64_test_start). */
static id cls(const char *n) { return (id)objc_getClass(n); }
static NSApplication *m64t_app(void) { id k = cls("NSApplication"); return k ? [k sharedApplication] : nil; }
#undef NSApp
#define NSApp m64t_app()

static void say(NSString *s) { fprintf(stderr, "m64: test %s\n", [s UTF8String]); }
static NSString *norm(NSString *t) {
    t = [t stringByReplacingOccurrencesOfString:@"…" withString:@"..."];
    return [[t stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]] lowercaseString];
}
static NSArray *shown(void) {
    NSMutableArray *a = [NSMutableArray array];
    for (NSWindow *w in [NSApp windows]) if ([w isVisible]) [a addObject:w];
    return a;
}
static NSWindow *target(void) {
    NSWindow *w = [NSApp keyWindow] ?: [NSApp mainWindow];
    if (w) return w;
    for (NSWindow *x in shown()) if (!w || x.frame.size.width * x.frame.size.height > w.frame.size.width * w.frame.size.height) w = x;
    return w;
}
static NSButton *find_button(NSView *v, NSString *title) {
    if ([v isKindOfClass:(Class)cls("NSButton")] && [norm([(NSButton *)v title]) isEqualToString:norm(title)] && [(NSButton *)v isEnabled]) return (NSButton *)v;
    for (NSView *s in [v subviews]) { NSButton *b = find_button(s, title); if (b) return b; }
    return nil;
}
static NSMenuItem *find_item(NSMenu *m, NSString *title) {
    for (NSMenuItem *i in [m itemArray]) {
        if ([norm([i title]) isEqualToString:norm(title)]) return i;
        if ([i submenu]) { [[i submenu] update]; NSMenuItem *r = find_item([i submenu], title); if (r) return r; }
    }
    return nil;
}
static void post_key(NSWindow *w, NSString *ch, NSEventModifierFlags f) {
    for (int down = 1; down >= 0; down--) {
        NSEvent *e = [cls("NSEvent") keyEventWithType:down ? NSEventTypeKeyDown : NSEventTypeKeyUp location:NSZeroPoint modifierFlags:f
                                     timestamp:[[NSProcessInfo processInfo] systemUptime] windowNumber:[w windowNumber] context:nil
                                    characters:ch charactersIgnoringModifiers:ch isARepeat:NO keyCode:0];
        [NSApp sendEvent:e];
    }
}

static void step(char op, NSString *arg) {
    switch (op) {
    case 'a': {
        NSButton *b = nil;
        for (NSWindow *w in shown()) if ((b = find_button([w contentView], arg))) break;
        if (b) { say([NSString stringWithFormat:@"button \"%@\" clicked in \"%@\"", arg, [[b window] title]]); [b performClick:nil]; }
        else say([NSString stringWithFormat:@"button \"%@\" missing", arg]);
        break; }
    case 'm': {
        NSMenuItem *i = find_item([NSApp mainMenu], arg);
        if (i && [i isEnabled]) { say([NSString stringWithFormat:@"menu \"%@\" chosen", [i title]]); [[i menu] performActionForItemAtIndex:[[i menu] indexOfItem:i]]; }
        else say([NSString stringWithFormat:@"menu \"%@\" %@", arg, i ? @"disabled" : @"missing"]);
        break; }
    case 'k': case '^': {
        NSWindow *w = target(); if (!w) { say(@"key: no window"); break; }
        for (NSUInteger k = 0; k < [arg length]; k++) post_key(w, [arg substringWithRange:NSMakeRange(k, 1)], op == '^' ? NSEventModifierFlagCommand : 0);
        say([NSString stringWithFormat:@"typed %@\"%@\" into \"%@\"", op == '^' ? @"Command+" : @"", arg, [w title]]);
        break; }
    case 'c': {
        NSWindow *w = target(); if (!w) { say(@"click: no window"); break; }
        NSArray *xy = [arg componentsSeparatedByString:@"/"]; CGFloat x = [xy[0] doubleValue], y = [xy count] > 1 ? [xy[1] doubleValue] : 0;
        NSPoint p = NSMakePoint(x, [[w contentView] bounds].size.height - y);
        for (int down = 1; down >= 0; down--)
            [NSApp sendEvent:[cls("NSEvent") mouseEventWithType:down ? NSEventTypeLeftMouseDown : NSEventTypeLeftMouseUp location:p modifierFlags:0
                                               timestamp:[[NSProcessInfo processInfo] systemUptime] windowNumber:[w windowNumber] context:nil
                                             eventNumber:0 clickCount:1 pressure:1]];
        say([NSString stringWithFormat:@"click %@ in \"%@\"", arg, [w title]]);
        break; }
    case 'l': {
        NSMutableArray *a = [NSMutableArray array];
        for (NSWindow *w in shown()) [a addObject:[NSString stringWithFormat:@"\"%@\" %.0fx%.0f", [w title], w.frame.size.width, w.frame.size.height]];
        say([NSString stringWithFormat:@"windows %lu: %@", (unsigned long)[a count], [a componentsJoinedByString:@", "]]);
        break; }
    case 'v': {
        id d = [NSApp delegate]; id v = nil;
        @try { v = [(NSObject *)d valueForKeyPath:arg]; } @catch (NSException *e) { v = [NSString stringWithFormat:@"(%@)", [e reason]]; }
        NSString *s = [[v description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
        s = [s stringByReplacingOccurrencesOfString:@"    " withString:@""];
        say([NSString stringWithFormat:@"value %@ = %@", arg, s]);
        break; }
    case 'o': {
        id d = [NSApp delegate];
        if ([d respondsToSelector:@selector(application:openFiles:)]) [d application:NSApp openFiles:@[arg]];
        else if ([d respondsToSelector:@selector(application:openFile:)]) [d application:NSApp openFile:arg];
        else { say([NSString stringWithFormat:@"open \"%@\": the delegate opens no files", arg]); break; }
        say([NSString stringWithFormat:@"opened \"%@\"", arg]);
        break; }
    case '#': {
        NSWindow *w = target(); NSView *v = [w contentView];
        if (!v) { say(@"picture: no window"); break; }
        NSBitmapImageRep *r = [v bitmapImageRepForCachingDisplayInRect:[v bounds]];
        [v cacheDisplayInRect:[v bounds] toBitmapImageRep:r];
        BOOL ok = [[r representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:arg atomically:YES];
        say([NSString stringWithFormat:@"picture of \"%@\" %ldx%ld %@ %@", [w title], (long)[r pixelsWide], (long)[r pixelsHigh], ok ? @"to" : @"NOT written to", arg]);
        break; }
    case 'q': say(@"quit"); [NSApp terminate:nil]; break;
    }
}

static void *runner(void *a) {
    @autoreleasepool {
        NSString *all = [NSString stringWithUTF8String:a];
        NSRange c = [all rangeOfString:@":"];
        usleep((useconds_t)[[all substringToIndex:c.location == NSNotFound ? 0 : c.location] intValue] * 1000);
        NSArray *steps = c.location == NSNotFound ? @[] : [[all substringFromIndex:c.location + 1] componentsSeparatedByString:@"|"];
        for (NSString *s in steps) {
            if ([s length] == 0) continue;
            char op = (char)[s characterAtIndex:0]; NSString *arg = [s substringFromIndex:1];
            if (op == 'w') { usleep((useconds_t)[arg intValue] * 1000); continue; }
            if (op == 'W') {
                __block int found = 0; NSString *want = [norm(arg) copy];
                for (int t = 0; t < 60 && !found; t++) {
                    dispatch_sync(dispatch_get_main_queue(), ^{ for (NSWindow *w in shown()) if ([norm([w title]) containsString:want]) found = 1; });
                    if (!found) usleep(500000);
                }
                say([NSString stringWithFormat:@"window \"%@\" %@", arg, found ? @"found" : @"missing (30 s)"]);
                [want release];
                continue;
            }
            /* q is sent without waiting: a quit may open a modal alert that the next step answers */
            if (op == 'q') dispatch_async(dispatch_get_main_queue(), ^{ step(op, arg); });
            else dispatch_sync(dispatch_get_main_queue(), ^{ @autoreleasepool { step(op, arg); } });
            usleep(700000);   /* the app draws and settles what the step changed before the next */
        }
    }
    return 0;
}

void m64_test_start(void) {
    const char *e = getenv("M64_TEST"); pthread_t t;
    if (!e || !*e) return;
    if (!objc_getClass("NSApplication") && !dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW | RTLD_GLOBAL)) {
        fprintf(stderr, "m64: test: AppKit could not be loaded: %s\n", dlerror()); return; }
    pthread_create(&t, 0, runner, strdup(e)); pthread_detach(t);
}
