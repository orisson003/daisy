// DAISY.app: the window is ui.html (WebKit); this file picks the game, runs convert.sh, and feeds its output to the page.
#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

@class App;
NSAlert *flaggedAlert(NSString *json);
@interface App : NSObject <NSApplicationDelegate, WKScriptMessageHandler, WKNavigationDelegate, NSOpenSavePanelDelegate>
@property NSWindow *win; @property WKWebView *web; @property NSURL *src; @property NSTask *task; @property NSString *done; @property int checkRc;
@property BOOL loaded, checked, converting; @property NSTimer *poll;
@property BOOL fullAccess;   // the game runs without the sandbox (the user's choice, docs/SECURITY.md)
@property BOOL allowFlagged;   // the user chose Allow Anyway for what the malware check flagged (this conversion only)
@property NSURL *gameDir; @property NSString *exeChoice;   // a dropped folder, and the program chosen in it (relative), if not DAISY's pick
- (void)chosen:(NSURL *)u;
@end

// Drops anywhere on the window go to the app (the page cannot see a dropped file's path); hover effects stay in the page.
@interface Web : WKWebView @property (weak) App *app; @end
@implementation Web
// the page fills the window under a transparent title bar, so the top strip (empty in the page) moves the window
- (void)mouseDown:(NSEvent *)e {
    if (e.locationInWindow.y > self.window.contentView.bounds.size.height - 40) [self.window performWindowDragWithEvent:e]; else [super mouseDown:e]; }
- (BOOL)prepareForDragOperation:(id<NSDraggingInfo>)s { return YES; }
- (BOOL)performDragOperation:(id<NSDraggingInfo>)s {
    NSURL *u = [NSURL URLFromPasteboard:s.draggingPasteboard]; [super draggingExited:s]; if (u.isFileURL) [self.app chosen:u]; return u != nil; }
@end

static NSString *js(NSString *s) {   // a JSON string literal
    NSData *d = [NSJSONSerialization dataWithJSONObject:@[s ?: @""] options:0 error:nil];
    NSString *a = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]; return [a substringWithRange:NSMakeRange(1, a.length - 2)]; }

@implementation App
- (NSString *)script { return [[NSBundle mainBundle] pathForResource:@"convert" ofType:@"sh"]; }
- (void)call:(NSString *)s { if (self.loaded) [self.web evaluateJavaScript:s completionHandler:nil]; }
- (void)applicationDidFinishLaunching:(NSNotification *)n {
    self.win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 680, MIN(880, NSScreen.mainScreen.visibleFrame.size.height - 40))
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView
        backing:NSBackingStoreBuffered defer:NO];
    self.win.title = @"DAISY"; self.win.titlebarAppearsTransparent = YES; self.win.titleVisibility = NSWindowTitleHidden;
    self.win.backgroundColor = [NSColor colorWithSRGBRed:0x11/255.0 green:0x18/255.0 blue:0x31/255.0 alpha:1]; self.win.minSize = NSMakeSize(520, 640);
    self.win.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    WKWebViewConfiguration *c = [WKWebViewConfiguration new]; [c.userContentController addScriptMessageHandler:self name:@"daisy"];
    Web *w = [[Web alloc] initWithFrame:self.win.contentView.bounds configuration:c]; w.app = self; w.navigationDelegate = self;
    w.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable; [w setValue:@NO forKey:@"drawsBackground"];
    self.web = w; self.win.contentView = w;
    NSURL *ui = [[NSBundle mainBundle] URLForResource:@"ui" withExtension:@"html"]; [w loadFileURL:ui allowingReadAccessToURL:ui.URLByDeletingLastPathComponent];
    [self.win center]; [self.win makeKeyAndOrderFront:nil]; [NSApp activateIgnoringOtherApps:YES];
    [self check];
}
- (void)check {   // only Apple's compiler can be missing; everything else ships inside the app
    __weak App *me = self;
    [self run:@[@"--check"] line:^(NSString *l) {} then:^(int rc) { me.checkRc = rc; me.checked = YES; [me sendReady];
        if (!rc) { [me.poll invalidate]; me.poll = nil; } }];
}
- (void)sendReady {
    if (!self.loaded || !self.checked) return;
    [self call:[NSString stringWithFormat:@"daisy.tools(%@)", self.checkRc ? @"false" : @"true"]];
    static BOOL autoDone;   // DAISY_AUTOCONVERT=1 with a game opened on the app presses Convert itself (unattended tests)
    if (!autoDone && !self.checkRc && self.src && getenv("DAISY_AUTOCONVERT")) { autoDone = YES; [self chosen:self.src]; [self call:@"document.getElementById('convert').click()"]; }
}
- (void)userContentController:(WKUserContentController *)u didReceiveScriptMessage:(WKScriptMessage *)m {
    NSString *cmd = [m.body isKindOfClass:NSDictionary.class] ? m.body[@"cmd"] : nil;
    if ([cmd isEqual:@"loaded"]) { self.loaded = YES; [self sendReady]; if (self.src) [self chosen:self.src]; }
    else if ([cmd isEqual:@"choose"]) [self choose];
    else if ([cmd isEqual:@"convert"]) { self.fullAccess = [m.body[@"full"] isKindOfClass:NSNumber.class] && [m.body[@"full"] boolValue]; [self convert]; }
    else if ([cmd isEqual:@"exe"] && !self.converting) { id p = m.body[@"path"]; self.exeChoice = [p isKindOfClass:NSString.class] && [p length] ? p : nil; }
    else if ([cmd isEqual:@"chooseExe"]) [self chooseExe];
    else if ([cmd isEqual:@"tools"]) {   // Apple's installer runs on its own; look again every 5 s until the compiler is there
        [self run:@[@"--install-tools"] line:^(NSString *l) {} then:^(int rc) {}];
        [self.poll invalidate]; __weak App *me = self;
        self.poll = [NSTimer scheduledTimerWithTimeInterval:5 repeats:YES block:^(NSTimer *t) { if (!me.task.running) [me check]; }]; }
    else if ([cmd isEqual:@"sendlogs"] && !self.converting) [self sendLogs:m.body[@"notes"] contact:m.body[@"contact"]];
    else if ([cmd isEqual:@"reveal"] && self.done) [[NSWorkspace sharedWorkspace] selectFile:self.done inFileViewerRootedAtPath:@""];
}
- (void)webView:(WKWebView *)v decidePolicyForNavigationAction:(WKNavigationAction *)a decisionHandler:(void (^)(WKNavigationActionPolicy))h {
    h(a.request.URL.isFileURL ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel); }   // the page never leaves the bundle
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a { return YES; }
- (void)applicationWillTerminate:(NSNotification *)n { if (self.task.running) [self.task terminate]; }
- (void)application:(NSApplication *)a openURLs:(NSArray<NSURL *> *)urls { if (urls.firstObject.isFileURL) [self chosen:urls.firstObject]; }
- (void)chosen:(NSURL *)u {
    if (self.converting) return; self.src = u; self.exeChoice = nil;
    NSNumber *dir = nil; [u getResourceValue:&dir forKey:NSURLIsDirectoryKey error:nil];
    NSString *ext = u.pathExtension.uppercaseString, *kind = dir.boolValue ? @"DIR" : (ext.length && ext.length <= 4 ? ext : @"FILE"), *size;
    if (dir.boolValue) size = @"Folder";
    else { NSNumber *b = nil; [u getResourceValue:&b forKey:NSURLFileSizeKey error:nil]; size = [NSByteCountFormatter stringFromByteCount:b.longLongValue countStyle:NSByteCountFormatterCountStyleFile]; }
    [self call:[NSString stringWithFormat:@"daisy.chosen(%@,%@,%@)", js(u.lastPathComponent), js(size), js(kind)]];
    self.gameDir = dir.boolValue ? u : nil; if (self.gameDir && self.loaded) [self candidates:u];
}
// The game's programs, best first, with why: the page lists them when more than one could be the game. Only for a
// folder: an installer or archive is unpacked during the conversion, and a dropped .exe is already the choice.
- (void)candidates:(NSURL *)u {
    __weak App *me = self; NSMutableArray *lines = [NSMutableArray new];
    [self run:@[@"--candidates", u.path] env:nil line:^(NSString *l) { [lines addObject:l]; } then:^(int rc) {
        if (![me.src isEqual:u] || me.converting) return;   // another game was chosen meanwhile
        NSDictionary *j = nil;
        for (NSString *l in lines.reverseObjectEnumerator) if ([l hasPrefix:@"{"]) {
            id o = [NSJSONSerialization JSONObjectWithData:[l dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
            j = [o isKindOfClass:NSDictionary.class] ? o : nil; break; }
        NSArray *c = [j[@"candidates"] isKindOfClass:NSArray.class] ? j[@"candidates"] : @[];
        NSString *list = [[NSString alloc] initWithData:[NSJSONSerialization dataWithJSONObject:c options:0 error:nil] encoding:NSUTF8StringEncoding] ?: @"[]";
        [me call:[NSString stringWithFormat:@"daisy.candidates(%@,%d)", list, [j[@"plausible"] isKindOfClass:NSNumber.class] ? [j[@"plausible"] intValue] : 0]];
    }];
}
// "Choose the program...": an .exe inside the game's folder, passed to the converter as DAISY_EXE
- (void)chooseExe {
    if (!self.gameDir || self.converting) return;
    NSOpenPanel *p = [NSOpenPanel openPanel]; p.canChooseFiles = YES; p.canChooseDirectories = NO; p.directoryURL = self.gameDir; p.delegate = self;
    p.message = @"Choose the game's program (Windows .exe or Linux program) inside its folder"; p.prompt = @"Choose";
    [p beginSheetModalForWindow:self.win completionHandler:^(NSModalResponse r) {
        NSString *rel = r == NSModalResponseOK ? [self inGame:p.URL] : nil; if (!rel || self.converting) return;
        self.exeChoice = rel; [self call:[NSString stringWithFormat:@"daisy.exeChosen(%@)", js(rel)]]; }];
}
- (NSString *)inGame:(NSURL *)u {   // the path relative to the game's folder, or nil outside it: the game reads everything from there
    NSString *d = self.gameDir.URLByResolvingSymlinksInPath.path, *f = u.URLByResolvingSymlinksInPath.path;
    return d && [f hasPrefix:[d stringByAppendingString:@"/"]] ? [f substringFromIndex:d.length + 1] : nil; }
- (BOOL)panel:(id)s shouldEnableURL:(NSURL *)u {   // folders to look in; only .exe files inside the game's folder to pick
    NSNumber *dir = nil; [u getResourceValue:&dir forKey:NSURLIsDirectoryKey error:nil];
    // a Windows program, or a Linux one (no extension, or .x86_64/.x86/.bin/.AppImage): intake checks what it is
    NSString *x = u.pathExtension.lowercaseString;
    return dir.boolValue || ([@[@"exe", @"", @"x86_64", @"x86", @"bin", @"appimage"] containsObject:x] && [self inGame:u] != nil); }
- (void)choose {
    NSOpenPanel *p = [NSOpenPanel openPanel]; p.canChooseDirectories = YES; p.canChooseFiles = YES; p.message = @"Choose a Windows game or program (its .exe, folder, installer or archive), an old Mac app, or audio plug-ins (.vst, .dll, a folder or zip of them)";
    [p beginSheetModalForWindow:self.win completionHandler:^(NSModalResponse r) { if (r == NSModalResponseOK) [self chosen:p.URL]; }];
}
/* The malware check matched (tools/malscan.py): say which files, what each matched and what that means, and let the
   user decide. Don't Allow is the default (Return); Allow Anyway converts it, sandboxed whatever else is
   chosen (convert.sh). */
- (void)warnFlagged:(NSString *)json {
    NSAlert *al = flaggedAlert(json);
    __weak App *me = self;
    [al beginSheetModalForWindow:self.win completionHandler:^(NSModalResponse rc) {
        if (rc != NSAlertSecondButtonReturn) return;   /* Don't Allow (Return) */
        me.allowFlagged = YES;
        [me call:@"document.getElementById('convert').click()"];   /* the normal Convert path, with the choice */
    }];
}
NSAlert *flaggedAlert(NSString *json) {
    NSDictionary *r = [NSJSONSerialization JSONObjectWithData:[json dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
    NSArray *m = [r isKindOfClass:NSDictionary.class] && [r[@"matches"] isKindOfClass:NSArray.class] ? r[@"matches"] : @[];
    NSMutableString *list = [NSMutableString new]; NSUInteger shown = 0; BOOL cert = NO;
    for (NSDictionary *x in m) {
        if (![x isKindOfClass:NSDictionary.class]) continue;
        for (NSDictionary *a in ([x[@"about"] isKindOfClass:NSArray.class] ? x[@"about"] : @[])) {
            if (shown++ >= 6) continue;
            NSString *kind = [a[@"kind"] length] ? [NSString stringWithFormat:@" (%@)", a[@"kind"]] : @"";
            if ([[a[@"category"] description] containsString:@"cert"] || [[a[@"kind"] description] containsString:@"cert"]) cert = YES;
            [list appendFormat:@"\u2022 %@ \u2014 %@%@%@%@\n", x[@"file"], a[@"family"], kind, [a[@"description"] length] ? @": " : @"", a[@"description"] ?: @""];
        }
    }
    if (shown > 6) [list appendFormat:@"\u2022 and %lu more\n", (unsigned long)(shown - 6)];
    NSAlert *al = [NSAlert new]; al.alertStyle = NSAlertStyleCritical;
    al.messageText = @"DAISY thinks this download may contain malware";
    al.informativeText = [NSString stringWithFormat:
        @"Before converting, DAISY checks every program against known-malware signatures (open rules from ReversingLabs). These files matched:\n\n%@\n"
        @"What this means: %@ Signatures like these are specific, but they can match safe software now and then, for example a tool that "
        @"bundles code also found in malware, or a security or system tool. Cracked and pirated downloads are where real matches turn up most.\n\n"
        @"Don't Allow: nothing is converted and nothing on your Mac is changed. Choose this if you are not sure where the download came from.\n\n"
        @"Allow Anyway: DAISY converts it, and it always runs in a sandbox, cut off from your other files, and macOS checks it again the first time you open it.",
        list, cert ? @"the file is signed with a code-signing certificate known to have been stolen or used to sign malware, or it contains code patterns of a known malware family."
                   : @"the file contains code patterns that belong to the malware family named."];
    NSButton *no = [al addButtonWithTitle:@"Don't Allow"]; no.keyEquivalent = @"\r";
    NSButton *yes = [al addButtonWithTitle:@"Allow Anyway"]; yes.keyEquivalent = @""; if (@available(macOS 11.0, *)) yes.hasDestructiveAction = YES;
    return al;
}
- (void)convert {
    if (!self.src || self.converting) return; self.converting = YES; self.done = nil; __weak App *me = self; __block NSString *fail = nil;
    NSMutableString *all = [NSMutableString new];   // the whole run, kept next to the tools for a failed conversion
    NSMutableString *notes = [NSMutableString new];
    NSMutableDictionary *env = [NSMutableDictionary new]; if (self.exeChoice) env[@"DAISY_EXE"] = self.exeChoice;
    if (self.allowFlagged) env[@"DAISY_ALLOW_FLAGGED"] = @"1";   /* Allow Anyway, from the malware warning */
    self.allowFlagged = NO;
    __block NSString *flagged = nil;
    env[@"DAISY_FULL_ACCESS"] = self.fullAccess ? @"1" : @"0";   /* the checkbox decides, each conversion */
    [self run:@[self.src.path] env:env.count ? env : nil line:^(NSString *l) { if (![l hasPrefix:@"PROGRESS "]) [all appendFormat:@"%@\n", l];
        if ([l hasPrefix:@"DONE "]) me.done = [l substringFromIndex:5];
        else if ([l hasPrefix:@"FAILED: "]) fail = [l substringFromIndex:8];
        else if ([l hasPrefix:@"NOTE "]) [notes appendFormat:@" %@", [l substringFromIndex:5]];   /* sandbox, quarantine */
        else if ([l hasPrefix:@"FLAGGED "]) flagged = [l substringFromIndex:8];   /* the malware check's findings (JSON) */
        else if ([l hasPrefix:@"STAGE "]) [me call:[NSString stringWithFormat:@"daisy.stage(%@)", js([l substringFromIndex:6])]];
        else if ([l hasPrefix:@"PROGRESS "]) [me call:[NSString stringWithFormat:@"daisy.progress(%d)", [l substringFromIndex:9].intValue]];
    } then:^(int rc) { me.converting = NO;
        [all appendFormat:@"exit %d\n", rc];
        [all writeToFile:[NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/DAISY/last-run.log"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
        /* plug-ins: "DONE <Plug-Ins folder> (<n> plug-ins: A.vst A.component ...)"; Show opens that folder */
        NSString *plugs = nil; NSRange pr = me.done ? [me.done rangeOfString:@" plug-ins:"] : NSMakeRange(NSNotFound, 0);
        if (pr.location != NSNotFound) {
            NSRange open = [me.done rangeOfString:@" (" options:NSBackwardsSearch range:NSMakeRange(0, pr.location)];
            if (open.location != NSNotFound) { int n = [me.done substringFromIndex:open.location + 2].intValue; me.done = [me.done substringToIndex:open.location];
                plugs = [NSString stringWithFormat:@"Done. %d plug-in%@ installed in %@ as VST 3, CLAP, VST 2 and Audio Unit. Open your music app to use %@.", n, n == 1 ? @" is" : @"s are", me.done.stringByAbbreviatingWithTildeInPath, n == 1 ? @"it" : @"them"]; }
        }
        NSString *msg = plugs ?: me.done ? [NSString stringWithFormat:@"Done. %@ is in %@.%@", me.done.lastPathComponent, me.done.stringByDeletingLastPathComponent.stringByAbbreviatingWithTildeInPath, notes]
                                : [@"Conversion failed: " stringByAppendingString:fail ?: @"the converter stopped unexpectedly"];
        if (flagged && !me.done) msg = @"Not converted: DAISY's malware check flagged this download.";
        [me call:[NSString stringWithFormat:@"daisy.finish(%@,%@)", me.done ? @"true" : @"false", js(msg)]];
        if (flagged && !me.done) [me warnFlagged:flagged];
    }];
}
// The Send logs button: the converter zips DAISY's own logs (names and home folder taken out) and uploads them.
- (void)sendLogs:(id)notes contact:(id)contact {
    NSString *v = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"?";
    __block NSString *res = nil; __weak App *me = self;
    [self run:@[@"--send-logs", v, [notes isKindOfClass:NSString.class] ? notes : @"", [contact isKindOfClass:NSString.class] ? contact : @""]
         line:^(NSString *l) { if ([l hasPrefix:@"SENT "] || [l hasPrefix:@"SAVED "] || [l hasPrefix:@"FAILED: "]) res = l; }
         then:^(int rc) {
        NSString *kind = [res hasPrefix:@"SENT "] ? @"sent" : [res hasPrefix:@"SAVED "] ? @"saved" : @"failed";
        NSString *text = [res hasPrefix:@"SENT "] ? [res substringFromIndex:5] : [res hasPrefix:@"SAVED "] ? [res substringFromIndex:6]
                       : res ? [res substringFromIndex:8] : @"the log tool stopped unexpectedly";
        [me call:[NSString stringWithFormat:@"daisy.logsDone(%@,%@)", js(kind), js([text stringByAbbreviatingWithTildeInPath])]]; }];
}
// Runs convert.sh (with `extra` added to its environment); each output line goes to `line` on the main thread, then
// `fin` with the exit code.
- (void)run:(NSArray *)args line:(void (^)(NSString *))line then:(void (^)(int))fin { [self run:args env:nil line:line then:fin]; }
- (void)run:(NSArray *)args env:(NSDictionary *)extra line:(void (^)(NSString *))line then:(void (^)(int))fin {
    NSTask *t = [NSTask new]; t.executableURL = [NSURL fileURLWithPath:@"/bin/bash"]; t.arguments = [@[self.script] arrayByAddingObjectsFromArray:args];
    NSMutableDictionary *env = [NSProcessInfo.processInfo.environment mutableCopy]; env[@"PATH"] = @"/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin";
    [env addEntriesFromDictionary:extra ?: @{}]; t.environment = env;
    NSPipe *p = [NSPipe pipe]; t.standardOutput = p; t.standardError = p; NSMutableData *buf = [NSMutableData new];
    dispatch_semaphore_t eof = dispatch_semaphore_create(0);
    void (^emit)(BOOL) = ^(BOOL all) {   // complete lines only, unless the pipe has closed
        for (;;) {
            NSRange r = [buf rangeOfData:[NSData dataWithBytes:"\n" length:1] options:0 range:NSMakeRange(0, buf.length)];
            if (r.location == NSNotFound && !(all && buf.length)) break;
            NSUInteger n = r.location == NSNotFound ? buf.length : r.location;
            NSString *l = [[NSString alloc] initWithData:[buf subdataWithRange:NSMakeRange(0, n)] encoding:NSUTF8StringEncoding] ?: @"";
            [buf replaceBytesInRange:NSMakeRange(0, MIN(n + 1, buf.length)) withBytes:NULL length:0];
            dispatch_async(dispatch_get_main_queue(), ^{ line(l); });
        } };
    p.fileHandleForReading.readabilityHandler = ^(NSFileHandle *h) {
        NSData *d = h.availableData;
        if (!d.length) { h.readabilityHandler = nil; emit(YES); dispatch_semaphore_signal(eof); return; }
        [buf appendData:d]; emit(NO); };
    t.terminationHandler = ^(NSTask *tt) { int rc = tt.terminationStatus;
        dispatch_semaphore_wait(eof, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));   // the last lines arrive before the result
        dispatch_async(dispatch_get_main_queue(), ^{ fin(rc); }); };
    NSError *e; self.task = t; if (![t launchAndReturnError:&e]) { line(e.localizedDescription); fin(1); }
}
@end

int main(void) { @autoreleasepool { NSApplication *a = [NSApplication sharedApplication]; App *d = [App new]; a.delegate = d; a.activationPolicy = NSApplicationActivationPolicyRegular; [a run]; } return 0; }
