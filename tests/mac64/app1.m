/* tests/mac64 app1: a small Cocoa app - a window of the program's own view class (drawRect: takes an NSRect: an
   aggregate of four doubles, passed in memory by SysV and in d0-d3 by Apple arm64), an app delegate, a timer that
   quits it. It prints what it saw and exits 0; run.sh needs a logged-in session (a window server). */
#import <Cocoa/Cocoa.h>

@interface View : NSView
@property int draws;
@end
@implementation View
- (void)drawRect:(NSRect)r {
    self.draws++;
    [[NSColor colorWithCalibratedRed:0.2 green:0.4 blue:0.8 alpha:1] setFill];
    NSRectFill(NSInsetRect(r, 10, 10));
    if (self.draws == 1) printf("drawRect %.0fx%.0f at %.0f,%.0f\n", r.size.width, r.size.height, r.origin.x, r.origin.y);
}
@end

@interface Delegate : NSObject <NSApplicationDelegate>
@property (strong) NSWindow *win;
@property (strong) View *view;
@end
@implementation Delegate
- (void)applicationDidFinishLaunching:(NSNotification *)n {
    self.win = [[NSWindow alloc] initWithContentRect:NSMakeRect(100, 100, 320, 200) styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                             backing:NSBackingStoreBuffered defer:NO];
    self.view = [[View alloc] initWithFrame:NSMakeRect(0, 0, 320, 200)];
    self.win.contentView = self.view;
    self.win.title = @"m64 app1";
    [self.win makeKeyAndOrderFront:nil];
    NSRect f = self.win.frame;
    printf("window %.0fx%.0f title %s\n", f.size.width, f.size.height, self.win.title.UTF8String);
    [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:NO block:^(NSTimer *t) {
        [self.view display];
        printf("draws>0 %d\n", self.view.draws > 0);
        fflush(stdout);
        [NSApp terminate:nil];
    }];
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a { return YES; }
@end

int main(void) {
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        Delegate *d = [Delegate new];
        app.delegate = d;
        [app run];
    }
    return 0;
}
